#include "CommandParserShared.h"

//==============================================================================
// Dataset / export commands (issue #42): dataset — measurement battery
// with optional scan / compression_family blocks; exportWav — offline
// dry/wet WAV export of the last measurement.
//==============================================================================

juce::String CommandParser::handleDatasetExportCommands (const juce::DynamicObject& obj, const juce::String& cmd)
{
    // --- dataset ---
    if (cmd == Protocol::Command::dataset)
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

        // --- battery spec table ---
        // One entry per protocol measure type: the session type/source to
        // run plus the per-run results/ok state. Declared here — per command,
        // outside the run lambda — so the state is fresh for every invocation
        // and the Export::Dataset pointers into it stay valid until
        // datasetToJSON runs.
        struct BatteryRun
        {
            const char* key;        // Protocol::MeasureType string
            MeasurementSession::Type type;
            MeasurementSession::Source source;
            const char* sourceStr;  // protocol source string ("signal"/"dynamic")
            MeasurementResults results;
            bool ok = false;
            bool inDefaultBattery;  // run when the request omits "types"
        };

        // stereo_width (issue #104) is opt-in: it costs two 5 s sweeps and only
        // makes sense for stereo plugins, so it is NOT part of the default
        // battery (the 4-type default response stays unchanged) — listing it in
        // "types" adds the dataset stereo_width block.
        BatteryRun battery[] = {
            { Protocol::MeasureType::freq,        MeasurementSession::Type::frequencyResponse, MeasurementSession::Source::signal,  Protocol::Source::signal,  {}, false, true },
            { Protocol::MeasureType::harmonic,    MeasurementSession::Type::harmonicAnalysis,  MeasurementSession::Source::signal,  Protocol::Source::signal,  {}, false, true },
            { Protocol::MeasureType::compression, MeasurementSession::Type::compressionCurve, MeasurementSession::Source::signal,  Protocol::Source::signal,  {}, false, true },
            { Protocol::MeasureType::grTimeline,  MeasurementSession::Type::grTimeline,       MeasurementSession::Source::dynamic, Protocol::Source::dynamic, {}, false, true },
            { Protocol::MeasureType::stereoWidth, MeasurementSession::Type::stereoWidth,       MeasurementSession::Source::signal,  Protocol::Source::signal,  {}, false, false },
        };

        // Locates a battery entry by protocol key (nullptr when the key is
        // unknown — the type validation below rejects unknown keys).
        auto batteryRunFor = [&] (const juce::String& key) -> BatteryRun*
        {
            for (auto& b : battery)
                if (key == b.key)
                    return &b;
            return nullptr;
        };

        // --- measurement types (validated BEFORE any block runs) ---
        // Omitted → the default 4-type battery; an explicit empty array
        // requests no battery (a scan/compression_family-only dataset is
        // still valid); an unknown string fails the whole command.
        std::vector<juce::String> requestedTypes;
        auto typesVar = obj.getProperty ("types");
        if (! typesVar.isArray())
        {
            for (const auto& b : battery)
                if (b.inDefaultBattery)
                    requestedTypes.push_back (juce::String (b.key));
        }
        else
        {
            for (int i = 0; i < typesVar.size(); ++i)
            {
                const auto t = typesVar[i].toString();
                if (batteryRunFor (t) == nullptr)
                    return Protocol::makeResponse (false, R"("error":"unknown measure type")");
                requestedTypes.push_back (t);
            }
        }

        // --- frequency-response excitation (optional; default sweep) ---
        // Applies to every frequency_response measurement in the dataset —
        // the battery freq block AND the optional scan block share one
        // excitation; an unknown value skips the freq block (deterministic
        // partial failure, mirroring the scan/compression_family block
        // validation).
        bool freqExcitationValid = true;
        bool freqExcitationMLS = false;
        auto excitationStr = obj.getProperty ("excitation").toString();
        if (excitationStr.isEmpty())
            excitationStr = Protocol::Excitation::sweep;
        if (excitationStr == Protocol::Excitation::mls)
            freqExcitationMLS = true;
        else if (excitationStr != Protocol::Excitation::sweep)
            freqExcitationValid = false;

        // Apply the (validated) excitation up front so the whole dataset —
        // including the scan block when the battery omits frequency_response —
        // measures with the requested excitation (review fix).
        session->setFreqExcitation (freqExcitationValid ? freqExcitationMLS : false);

        // Export path: the dataset command has no input file, so "path"
        // always names the JSON destination.
        auto path = obj.getProperty ("path").toString();

        // Crash protection: mirror the captured dry/wet audio to a WAV file
        // next to the export JSON (same as measure/scan; the last run's
        // append wins).
        session->getResult().setFlushConfig (wavPathFor (path), kDefaultFlushIntervalSec);

        if (statusCallback)
            juce::MessageManager::callAsync ([this] { statusCallback ("Collecting dataset..."); });

        // Body of the dataset: run the battery, the optional scan and the
        // optional compression family, aggregate everything into one Export::
        // Dataset package and write it. Extracted as a reusable lambda so
        // both the sync (message-thread) and async (IPC-thread → message-
        // thread dispatch) paths share it.
        auto runDataset = [&]() -> juce::String
        {
            // --- battery: run each requested type with its fixed source ---
            // Source mapping (v1, not overridable): freq/harmonic/compression
            // → signal; gr_timeline → dynamic (so the tau estimate is valid).
            // Runs in the order the caller listed the types (requestedTypes
            // is the source of truth); results/ok accumulate in the battery
            // table, which outlives datasetToJSON below.
            for (const auto& t : requestedTypes)
            {
                BatteryRun* run = batteryRunFor (t);
                if (run == nullptr)
                    continue;   // unreachable — requestedTypes was validated above

                // Unknown excitation: skip the frequency_response block only
                // (deterministic partial failure, like the scan block).
                if (run->type == MeasurementSession::Type::frequencyResponse
                    && ! freqExcitationValid)
                    continue;

                // Source-specific configuration — mirrors the measure command.
                // For the gr_timeline run this applies the same dynamic-carrier
                // defaults (carrier_start_hz = 10 kHz) the standalone measure
                // path relies on, keeping the tau estimate valid.
                auto sourceError = configureSessionSource (*session, obj, run->source);
                if (sourceError.isNotEmpty())
                    continue;   // skip this type; unreachable for signal/dynamic

                session->setSource (run->source);
                session->setMeasurementType (run->type);

                // Frequency-response excitation applies to the whole dataset.
                if (run->type == MeasurementSession::Type::frequencyResponse)
                    session->setFreqExcitation (freqExcitationMLS);

                juce::String error;
                if (runAndAnalyze (session, plugin, run->source, run->sourceStr, run->results, error))
                {
                    // Same guard as the single measure path: a mono /
                    // channel-mismatched plugin must not export an empty
                    // stereo_width block that looks like valid data.
                    if (run->results.type == MeasurementSession::Type::stereoWidth
                        && ! run->results.stereo.valid)
                    {
                        run->ok = false;
                        error = "stereo_width requires a stereo plugin, mono or channel-mismatched output";
                    }
                    else
                    {
                        run->ok = true;
                        // Issue #39: keep the last successful battery run (with
                        // its own per-source context) for exportData.
                        Export::Context runCtx = buildExportContext (plugin, *session,
                                                                     run->source, run->sourceStr);
                        {
                            std::lock_guard<std::mutex> lock (pluginLock);
                            lastResults = run->results;
                            lastExportContext = runCtx;
                            hasLastResults = true;
                        }
                    }
                }
                // Per-type failure: record types[type] = false and continue
                // with the next type.
            }

            // --- scan (optional block; deterministic partial failure) ---
            ScanEngine::ScanResult scanResult;
            bool scanOk = false;
            MeasurementSession::Type scanType = MeasurementSession::Type::frequencyResponse;

            auto scanVar = obj.getProperty ("scan");
            if (scanVar.isObject())
            {
                auto* scanObj = scanVar.getDynamicObject();
                auto paramId = scanObj->getProperty ("param_id").toString();
                auto valuesVar = scanObj->getProperty ("values");

                // Scan values must be numeric and normalized 0..1 (the
                // scan-command contract); invalid → the scan block is
                // skipped (deterministic partial failure).
                bool scanValid = ! paramId.isEmpty();

                std::vector<float> scanValues;
                if (scanValid)
                {
                    std::vector<double> parsedValues;
                    scanValid = parseNumberArray (valuesVar, parsedValues, 0.0, 1.0);
                    if (scanValid)
                    {
                        scanValues.reserve (static_cast<size_t> (parsedValues.size()));
                        for (const double dv : parsedValues)
                            scanValues.push_back (static_cast<float> (dv));
                    }
                }

                // Scan analysis type: default frequency_response; gr_timeline
                // (and anything unknown) is rejected for scans.
                if (scanValid)
                {
                    auto st = scanObj->getProperty ("type").toString();
                    if (st.isEmpty())
                        st = Protocol::MeasureType::freq;
                    if (st == Protocol::MeasureType::freq)
                        scanType = MeasurementSession::Type::frequencyResponse;
                    else if (st == Protocol::MeasureType::harmonic)
                        scanType = MeasurementSession::Type::harmonicAnalysis;
                    else if (st == Protocol::MeasureType::compression)
                        scanType = MeasurementSession::Type::compressionCurve;
                    else
                        scanValid = false;
                }

                // Parameter lookup by stable ID (scan-command pattern).
                if (scanValid && findParamByStableId (*plugin, paramId) == nullptr)
                    scanValid = false;

                if (scanValid)
                {
                    // The battery leaves the session on the dynamic source;
                    // reset it for the scan (signal, matching the standalone
                    // scan command's default).
                    session->setSource (MeasurementSession::Source::signal);
                    session->setMeasurementType (scanType);

                    ScanEngine engine;
                    engine.setPluginInstance (plugin);
                    engine.setSession (session);

                    // Per-round progress → status callback (e.g. "scan round 2/5").
                    scanResult = engine.run (paramId, scanValues, scanType,
                        [this] (int round, int totalRounds)
                        {
                            juce::MessageManager::callAsync ([this, round, totalRounds]
                            {
                                if (statusCallback)
                                    statusCallback ("scan round " + juce::String (round)
                                                    + "/" + juce::String (totalRounds));
                            });
                        });

                    // No rounds completed (round 1 failed or aborted) → the
                    // scan block is skipped (deterministic partial failure).
                    if (! scanResult.family.empty() && ! scanResult.cancelled)
                        scanOk = true;
                }
            }

            // --- compression_family (optional block) ---
            CompressionFamily::FamilyResult cfResult;
            bool cfOk = false;

            auto cfVar = obj.getProperty ("compression_family");
            if (cfVar.isObject())
            {
                auto* cfObj = cfVar.getDynamicObject();

                // levels_db / speeds may be omitted — internal defaults
                // [-12.0, 0.0] × [0.5, 1.0, 2.0]. Present but invalid
                // (non-array / empty / non-numeric) → block skipped.
                std::vector<double> levelsDB;
                std::vector<double> speeds;
                bool cfValid = true;

                auto levelsVar = cfObj->getProperty ("levels_db");
                if (levelsVar.isVoid())
                {
                    levelsDB = { -12.0, 0.0 };
                }
                else if (! parseNumberArray (levelsVar, levelsDB))
                {
                    cfValid = false;
                }

                auto speedsVar = cfObj->getProperty ("speeds");
                if (cfValid)
                {
                    if (speedsVar.isVoid())
                    {
                        speeds = { 0.5, 1.0, 2.0 };
                    }
                    else if (! parseNumberArray (speedsVar, speeds))
                    {
                        cfValid = false;
                    }
                }

                if (cfValid)
                {
                    // Per-cell progress → status callback.
                    cfResult = CompressionFamily::measure (plugin, session, levelsDB, speeds,
                        [this] (int done, int total)
                        {
                            juce::MessageManager::callAsync ([this, done, total]
                            {
                                if (statusCallback)
                                    statusCallback ("compression family " + juce::String (done)
                                                    + "/" + juce::String (total));
                            });
                        });

                    // Empty family (all cells failed) or cancellation → skip.
                    if (! cfResult.entries.empty() && ! cfResult.cancelled)
                        cfOk = true;
                }
            }

            // --- nonlinear_family (optional block, issue #102) ---
            // THD per input level. levels_db defaults to the -60..0 dBFS grid;
            // present but invalid (non-array / empty / non-numeric) → skipped.
            // segment_duration_sec is optional (default 3.0 s per tone): it
            // exists so a level grid does not have to cost 8 x 3 s of audio per
            // level, and it is what the unit tests shorten the run with.
            HarmonicFamily::FamilyResult nlResult;
            bool nlOk = false;

            auto nlVar = obj.getProperty ("nonlinear_family");
            if (nlVar.isObject())
            {
                auto* nlObj = nlVar.getDynamicObject();

                std::vector<double> levelsDB;
                bool nlValid = true;

                auto nlLevelsVar = nlObj->getProperty ("levels_db");
                if (nlLevelsVar.isVoid())
                {
                    levelsDB = { -60.0, -48.0, -36.0, -24.0, -12.0, -6.0, 0.0 };
                }
                else if (! parseNumberArray (nlLevelsVar, levelsDB))
                {
                    nlValid = false;
                }

                if (nlValid)
                {
                    // Optional per-tone duration; ignored when not > 0 so the
                    // session default (3.0 s) is untouched.
                    auto nlDurationVar = nlObj->getProperty ("segment_duration_sec");
                    double nlDurationSec = 0.0;
                    if (nlDurationVar.isDouble() || nlDurationVar.isInt()
                        || nlDurationVar.isInt64())
                    {
                        nlDurationSec = static_cast<double> (nlDurationVar);
                    }

                    // The measurement session is long-lived and shared with
                    // every command, so the shortened duration is restored as
                    // soon as this block is done — otherwise every later
                    // harmonic run in this process would silently measure a
                    // different excitation (same trap as the stale-MLS override
                    // guarded at the freq-source branch).
                    const double previousSegmentSec =
                        session->getHarmonicSegmentDurationSec();
                    if (nlDurationSec > 0.0)
                        session->setHarmonicSegmentDurationSec (nlDurationSec);

                    nlResult = HarmonicFamily::measure (session, levelsDB,
                        [this] (int done, int total)
                        {
                            juce::MessageManager::callAsync ([this, done, total]
                            {
                                if (statusCallback)
                                    statusCallback ("nonlinear family " + juce::String (done)
                                                    + "/" + juce::String (total));
                            });
                        });

                    session->setHarmonicSegmentDurationSec (previousSegmentSec);

                    // A cancelled run, or one where every level failed to
                    // measure, leaves no usable family → the block is skipped.
                    bool anyValidEntry = false;
                    for (const auto& entry : nlResult.entries)
                        anyValidEntry = anyValidEntry || entry.valid;
                    if (anyValidEntry && ! nlResult.cancelled)
                        nlOk = true;
                }
            }

            // All blocks failed → the whole dataset fails (S2/S3).
            bool anyBatteryOk = false;
            for (const auto& b : battery)
                anyBatteryOk = anyBatteryOk || b.ok;
            if (! anyBatteryOk && ! scanOk && ! cfOk && ! nlOk)
                return Protocol::makeResponse (false, R"("error":"all measurements failed")");

            // Export-path validation (issue #40): an empty path used to
            // write to File("")/File(".wav") in the CWD and still answer
            // ok:true. Checked here — after the all-fail determination —
            // so an empty battery (`types:[]`) still reports "all
            // measurements failed".
            if (path.isEmpty())
                return Protocol::makeResponse (false, R"("error":"invalid path")");

            // --- aggregate + export ---
            // Battery results/ok are addressed by protocol key (the table is
            // the single mapping between protocol keys and per-type state).
            auto* grRun   = batteryRunFor (Protocol::MeasureType::grTimeline);
            auto* freqRun = batteryRunFor (Protocol::MeasureType::freq);
            auto* harmRun = batteryRunFor (Protocol::MeasureType::harmonic);
            auto* compRun = batteryRunFor (Protocol::MeasureType::compression);
            auto* stereoRun = batteryRunFor (Protocol::MeasureType::stereoWidth);

            Export::Dataset dataset;
            dataset.scan = scanOk ? &scanResult : nullptr;
            dataset.scanType = scanType;
            dataset.compressionFamily = cfOk ? &cfResult : nullptr;
            dataset.nonlinearFamily = nlOk ? &nlResult : nullptr;
            dataset.grTimeline = grRun->ok ? &grRun->results.gr : nullptr;
            dataset.grTau = grRun->ok ? &grRun->results.tau : nullptr;
            dataset.freq = freqRun->ok ? &freqRun->results.freq : nullptr;
            dataset.harmonic = harmRun->ok ? &harmRun->results.harmonic : nullptr;
            dataset.compression = compRun->ok ? &compRun->results.compression : nullptr;
            dataset.stereo = stereoRun->ok ? &stereoRun->results.stereo : nullptr;

            // Context source: the last successful battery type (dynamic when
            // the GR timeline ran, signal otherwise).
            MeasurementSession::Source ctxSource = MeasurementSession::Source::signal;
            juce::String ctxSourceStr = Protocol::Source::signal;
            if (grRun->ok)
            {
                ctxSource = MeasurementSession::Source::dynamic;
                ctxSourceStr = Protocol::Source::dynamic;
            }

            Export::Context ctx = buildExportContext (plugin, *session, ctxSource, ctxSourceStr);

            auto exportJson = Export::datasetToJSON (dataset, ctx);
            juce::File (path).getParentDirectory().createDirectory();
            // Issue #40: a failed export write must fail the command (the
            // bool return used to be ignored).
            if (! Export::writeToFile (exportJson, juce::File (path)))
            {
                CRASH_LOG_ERR ("Export", "dataset export write failed: " + path);
                return Protocol::makeResponse (false, R"("error":"export write failed")");
            }

            // Response "types" object always carries one key per battery entry
            // (true/false), derived from the battery table in protocol order.
            const int numBattery = static_cast<int> (sizeof (battery) / sizeof (battery[0]));
            juce::String d = R"("export_path":")" + escapeJsonString (path) + "\""
                           + R"(,"types":{)";
            for (int i = 0; i < numBattery; ++i)
            {
                d += R"(")" + juce::String (battery[i].key) + R"(":)" + juce::String (battery[i].ok ? "true" : "false");
                if (i < numBattery - 1)
                    d += ",";
            }
            d += R"(},"scan":)" + juce::String (scanOk ? "true" : "false")
               + R"(,"compression_family":)" + juce::String (cfOk ? "true" : "false")
               + R"(,"nonlinear_family":)" + juce::String (nlOk ? "true" : "false");
            return Protocol::makeResponse (true, d);
        };

        // Blocking dispatch mirrors measure/scan (see
        // dispatchToMessageThread).
        return dispatchToMessageThread (runDataset);
    }

    // --- exportWav ---
    // Exports the last measurement's captured dry/wet (plus bypass = dry
    // copy) as a single 24-bit PCM WAV — see WavExporter. Pure offline
    // export of the in-memory session result; no measurement runs here.
    if (cmd == Protocol::Command::exportWav)
    {
        // sessionPtr is set once before the pipe server starts (never swapped
        // at runtime), so reading it lock-free is safe by construction.
        if (sessionPtr == nullptr)
            return Protocol::makeResponse (false, R"("error":"no session")");

        auto& result = sessionPtr->getResult();
        if (result.getNumRecordedSamples() <= 0)
            return Protocol::makeResponse (false, R"("error":"no measurement result")");

        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"path required")");

        // Derive the .wav path the same way the measure/scan crash-protection
        // mirror does: ".json" → ".wav" swap, else append ".wav".
        auto wavFile = wavPathFor (path);

        const bool success = WavExporter::exportTracks (result.getDryBuffer(),
                                                        result.getWetBuffer(),
                                                        result.getSampleRate(),
                                                        wavFile);
        if (! success)
            return Protocol::makeResponse (false, R"("error":"wav export failed")");

        return Protocol::makeResponse (true, R"("wav_path":")" + escapeJsonString (wavFile.getFullPathName()) + "\"");
    }

    // --- exportData ---
    // Re-exports the current/last measurement result as a dataset JSON to
    // the given path (issue #39 — Protocol.h declared exportData but
    // handleCommand had no branch, so it always answered "unknown cmd").
    // Pure offline export: no measurement runs here. The result + frozen
    // export context were captured at measurement time by the measure and
    // dataset bodies (lastResults).
    if (cmd == Protocol::Command::exportCmd)
    {
        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"invalid path")");

        MeasurementResults last;
        Export::Context ctx;
        bool hasLast = false;
        {
            // Issue #33 D2 pattern: copy under the lock (the writing bodies
            // run on the message thread), use outside.
            std::lock_guard<std::mutex> lock (pluginLock);
            last = lastResults;
            ctx = lastExportContext;
            hasLast = hasLastResults;
        }

        if (! hasLast)
            return Protocol::makeResponse (false, R"("error":"no measurement result")");

        // Serialise the stored result the same way the originating command
        // did: raw captures (non-signal, non-GR) are raw_capture JSON;
        // everything else becomes a single-block dataset package.
        juce::String exportJson;
        if (last.source != Protocol::Source::signal
            && last.type != MeasurementSession::Type::grTimeline)
        {
            exportJson = Export::rawCaptureToJSON (last.rawSamples, last.rawSampleRate,
                                                   ctx.blockSize, ctx);
        }
        else
        {
            Export::Dataset dataset;
            switch (last.type)
            {
                case MeasurementSession::Type::frequencyResponse:
                    dataset.freq = &last.freq;
                    break;
                case MeasurementSession::Type::harmonicAnalysis:
                    dataset.harmonic = &last.harmonic;
                    break;
                case MeasurementSession::Type::compressionCurve:
                    dataset.compression = &last.compression;
                    break;
                case MeasurementSession::Type::grTimeline:
                    dataset.grTimeline = &last.gr;
                    dataset.grTau = &last.tau;
                    break;
            }
            exportJson = Export::datasetToJSON (dataset, ctx);
        }

        // Directory policy mirrors the dataset command (create parents
        // before writing); a failed write fails the command (issue #40).
        juce::File (path).getParentDirectory().createDirectory();
        if (! Export::writeToFile (exportJson, juce::File (path)))
        {
            CRASH_LOG_ERR ("Export", "exportData write failed: " + path);
            return Protocol::makeResponse (false, R"("error":"export write failed")");
        }

        return Protocol::makeResponse (true, R"("export_path":")" + escapeJsonString (path) + "\"");
    }

    // Unreachable — the router dispatches only this family's commands.
    return Protocol::makeResponse (false, R"("error":"unknown cmd")");
}
