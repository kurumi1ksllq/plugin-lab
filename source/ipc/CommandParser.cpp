#include "CommandParser.h"
#include "Protocol.h"
#include "../analysis/Export.h"
#include "../analysis/ChildWavAnalyzer.h"
#include "../utils/CrashLog.h"
#include "../analysis/HarmonicAnalysis.h"
#include "../analysis/CompressionCurve.h"
#include "../analysis/GainReduction.h"
#include "../analysis/TimeConstants.h"
#include "../analysis/CompressionFamily.h"
#include "../analysis/HarmonicFamily.h"
#include "../analysis/MeasurementAnalysis.h"
#include "../analysis/WavExporter.h"

#include <cfloat>
#include <cmath>

namespace
{
// Returns true when `v` is a JSON number that converts to a finite double.
// juce::JSON::parse accepts overflow literals ("1e999" → +Infinity), and
// NaN/Infinity compare FALSE against every range check (`NaN <= 0.0` is
// false), so unfiltered they would flow into plugin parameters, durations
// and rates as garbage (issue #34/#41). Every numeric IPC field that ends
// up in a plugin parameter, a buffer size or a duration goes through this.
static bool isFiniteNumber (const juce::var& v, double& out)
{
    if (! (v.isDouble() || v.isInt() || v.isInt64()))
        return false;
    out = static_cast<double> (v);
    return std::isfinite (out);
}

// Upper bound for the noise-source duration (seconds). One hour of noise is
// already absurd for a measurement; without a bound a "duration" of 1e12
// would ask the sweep for ~4.8e16 samples at 48 kHz — an offline full-CPU
// capture with an unbounded CaptureBuffer and WAV mirror (issue #34).
constexpr double kMaxNoiseDurationSec = 3600.0;

/** Escape a string for embedding inside a JSON string literal. juce::String::quoted()
    only doubles quote chars — backslashes (Windows paths!) stay unescaped, which
    yields INVALID JSON (`\P`, `\C` are illegal escapes). See verifier V1 finding and
    analysis/AGENTS.md (Oracle P0-4: pluginName.quoted() 不转内部引号). */
juce::String escapeJsonString (const juce::String& s)
{
    juce::String out;
    out.preallocateBytes (s.getNumBytesAsUTF8() + 16);
    for (auto c : s)
    {
        switch (c)
        {
            case '\\': out += "\\\\"; break;
            case '"':  out += "\\\""; break;
            case '\n': out += "\\n";  break;
            case '\r': out += "\\r";  break;
            case '\t': out += "\\t";  break;
            default:   out += c;      break;
        }
    }
    return out;
}

// Runs a measurement and dispatches the analysis into `results` exactly as
// the measure command's lambda does: session->run(), then one analyzer
// matched to the session type (signal source), the GR-timeline dry/wet pair
// analysis (non-signal sources), or the raw-capture metadata (non-signal
// sources without GR). Returns false with `error` set on failure; does NOT
// write files or fire callbacks — export and notification stay in the
// caller. Shared by the measure and dataset commands.
static bool runAndAnalyze (MeasurementSession* session, juce::AudioPluginInstance* plugin,
                           MeasurementSession::Source source, const juce::String& sourceStr,
                           MeasurementResults& results, juce::String& error)
{
    if (! session->run())
    {
        error = R"("error":"measurement failed")";
        return false;
    }

    auto& result = session->getResult();

    results.type   = session->getType();
    results.source = sourceStr;

    if (source == MeasurementSession::Source::signal)
    {
        // Unreachable — the parsers reject gr_timeline for Source::signal;
        // the guard is kept from the old inline switch (defensive, and the
        // shared mapping returns an empty result rather than an error).
        if (session->getType() == MeasurementSession::Type::grTimeline)
        {
            error = R"("error":"gr_timeline requires a non-signal source")";
            return false;
        }

        // One type→analyzer mapping (issue #42): the dispatch + latency
        // setup lives in MeasurementAnalysis, shared with ScanEngine.
        auto analysed = MeasurementAnalysis::analyzeByType (*session, plugin->getLatencySamples());
        results.freq        = std::move (analysed.freq);
        results.harmonic    = std::move (analysed.harmonic);
        results.compression = std::move (analysed.compression);
        results.stereo      = std::move (analysed.stereo);
    }
    else if (session->getType() == MeasurementSession::Type::grTimeline)
    {
        // GR timeline analysis (T4.4): gain reduction over the
        // recorded dry/wet pair, then attack/release time constants.
        //
        // - GainReduction reports the wet/dry ratio (negative dB for
        //   a compressor); the exported timeline keeps that convention.
        // - TimeConstants needs controlled envelope edges: the dynamic
        //   source has them (auto-detected via CompressionFamily); the
        //   file/noise sources are real-world material with no
        //   controlled edges, so their markers stay empty and the tau
        //   estimate is invalid by design (GR timeline still exported).
        // - A 1 ms RMS window (matching CompressionFamily's internal
        //   configuration) keeps enough timeline points to resolve a
        //   few-ms attack edge; the default 5 ms window blurs it away.
        results.gr = GainReduction::analyze (result.getDryBuffer(),
                                             result.getWetBuffer(),
                                             result.getSampleRate(),
                                             plugin->getLatencySamples(),
                                             0.001);

        TimeConstants::EventMarkers markers;
        if (source == MeasurementSession::Source::dynamic)
        {
            // detectMarkers and TimeConstants expect positive dB =
            // reduction; GainReduction reports the wet/dry ratio
            // (negative dB for a compressor). Negate a copy for the
            // edge detection AND the tau estimate (CompressionFamily
            // pattern — the exported timeline is NOT negated).
            auto grPositive = results.gr;
            for (auto& p : grPositive.timeline)
                p.grDB = -p.grDB;
            markers = CompressionFamily::detectMarkers (grPositive);
            results.tau = TimeConstants::estimate (grPositive, markers,
                                                   result.getSampleRate());
        }
        else
        {
            // file/noise sources have no controlled envelope edges:
            // markers stay empty and the tau estimate is invalid by
            // design (GR timeline still exported).
            results.tau = TimeConstants::estimate (results.gr, markers,
                                                   result.getSampleRate());
        }
    }
    else
    {
        // Raw capture: record-only export, no analysis (phase 4).
        results.rawSamples    = result.getNumRecordedSamples();
        results.rawSampleRate = result.getSampleRate();
    }

    return true;
}

// Serialises a completed measurement result into the export JSON, matching
// the type dispatch of the measure command's lambda. Raw captures
// (non-signal sources without GR-timeline analysis) are exported via
// rawCaptureToJSON. Shared by the measure and dataset commands.
static juce::String exportResultsToJSON (const MeasurementResults& results, const Export::Context& ctx,
                                         int blockSize)
{
    // Raw capture: record-only export, no analysis (phase 4).
    if (results.source != Protocol::Source::signal
        && results.type != MeasurementSession::Type::grTimeline)
        return Export::rawCaptureToJSON (results.rawSamples, results.rawSampleRate, blockSize, ctx);

    switch (results.type)
    {
        case MeasurementSession::Type::frequencyResponse:
            return Export::freqResponseToJSON (results.freq, ctx);

        case MeasurementSession::Type::harmonicAnalysis:
            return Export::harmonicAnalysisToJSON (results.harmonic, ctx);

        case MeasurementSession::Type::compressionCurve:
            return Export::compressionCurveToJSON (results.compression, ctx);

        case MeasurementSession::Type::grTimeline:
            return Export::grTimelineToJSON (results.gr, results.tau, ctx);

        case MeasurementSession::Type::stereoWidth:
            return Export::stereoWidthToJSON (results.stereo, ctx);
    }

    // Unreachable — MeasurementSession::Type is exhaustive above.
    return {};
}
}  // namespace

// Crash-protection WAV mirror: every measure/scan command flushes the
// captured dry/wet audio to a 24-bit .wav file (see CaptureBuffer::
// setFlushConfig) so a plugin crash — which kills the process — still
// leaves the audio recorded up to the last flush boundary.
constexpr double kDefaultFlushIntervalSec = 5.0;

// Maps the protocol source string to the session source enum. Returns false
// when the value is not a known protocol source; callers respond with the
// "unknown source" error.
static bool parseSource (const juce::String& sourceStr, MeasurementSession::Source& source)
{
    if      (sourceStr == Protocol::Source::signal)  source = MeasurementSession::Source::signal;
    else if (sourceStr == Protocol::Source::file)    source = MeasurementSession::Source::file;
    else if (sourceStr == Protocol::Source::noise)   source = MeasurementSession::Source::noise;
    else if (sourceStr == Protocol::Source::dynamic) source = MeasurementSession::Source::dynamic;
    else return false;

    return true;
}

// Applies the source-specific session configuration: the input file path
// (with existence check) for the file source, the noise generator settings
// for the noise source, and the carrier frequency / sweep-start for the
// dynamic source. Returns an error message when the configuration is
// invalid (empty string on success); callers respond with it. Shared by
// the measure and scan commands.
static juce::String configureSessionSource (MeasurementSession& session, const juce::DynamicObject& obj,
                                            MeasurementSession::Source source)
{
    if (source == MeasurementSession::Source::file)
    {
        // For the file source "path" names the INPUT audio file (the
        // export path is disambiguated via "export_path" below).
        auto inputPath = obj.getProperty ("path").toString();
        if (inputPath.isEmpty())
            return R"("error":"path required")";
        juce::File inputFile (inputPath);
        if (! inputFile.existsAsFile())
            return R"("error":"file not found")";
        session.setFilePath (inputFile);
    }
    else if (source == MeasurementSession::Source::noise)
    {
        NoiseGenerator::Type noiseType = NoiseGenerator::Type::white;
        auto noiseTypeStr = obj.getProperty ("noise_type").toString();
        if (noiseTypeStr == "pink")
            noiseType = NoiseGenerator::Type::pink;
        else if (! noiseTypeStr.isEmpty() && noiseTypeStr != "white")
            return R"("error":"unknown noise type")";

        double duration = 2.0;
        if (obj.hasProperty ("duration"))
        {
            // Issue #34: reject non-finite, non-positive and unbounded
            // durations (1e12 s would be ~4.8e16 samples at 48 kHz — an
            // unbounded capture + WAV mirror).
            if (! isFiniteNumber (obj.getProperty ("duration"), duration)
                || duration <= 0.0 || duration > kMaxNoiseDurationSec)
                return R"("error":"invalid duration")";
        }

        uint32_t seed = 0x2E42A5;
        if (obj.hasProperty ("seed"))
        {
            // Issue #34 sweep: a non-number seed would silently coerce (a
            // NaN seed is an out-of-range int64 cast).
            double seedValue = 0.0;
            if (! isFiniteNumber (obj.getProperty ("seed"), seedValue))
                return R"("error":"invalid seed")";
            seed = static_cast<uint32_t> (static_cast<int64_t> (seedValue));
        }

        session.setNoiseConfig (noiseType, duration, seed);
    }
    else if (source == MeasurementSession::Source::dynamic)
    {
        // Issue #34 sweep: the carrier fields flow into the dynamic signal
        // generator — a non-finite value would poison every generated
        // sample (and the GR/tau analysis downstream).
        if (obj.hasProperty ("carrier_freq"))
        {
            double carrierHz = 0.0;
            if (! isFiniteNumber (obj.getProperty ("carrier_freq"), carrierHz))
                return R"("error":"invalid carrier_freq")";
            session.setDynamicCarrierFreq (carrierHz);
        }

        // The carrier sweep must start high enough that the detector is
        // not polluted by low-frequency carrier wobble (otherwise the GR
        // attack edge is corrupted and tau comes back invalid). Default
        // to 10 kHz, matching CompressionFamily's internal configuration.
        double carrierStartHz = 10000.0;
        if (obj.hasProperty ("carrier_start_hz"))
        {
            if (! isFiniteNumber (obj.getProperty ("carrier_start_hz"), carrierStartHz))
                return R"("error":"invalid carrier_start_hz")";
        }
        session.setDynamicCarrierStartHz (carrierStartHz);
    }

    return {};
}

// Resolves the export path for a command: "export_path" for the file
// source (where "path" names the input audio file), "path" otherwise.
// Falls back to <current directory>/<defaultFileName> when omitted. The
// default file name differs per command (measure/scan) and per source.
static juce::String resolveExportPath (const juce::DynamicObject& obj, MeasurementSession::Source source,
                                       const juce::String& defaultFileName)
{
    auto path = (source == MeasurementSession::Source::file)
                    ? obj.getProperty ("export_path").toString()
                    : obj.getProperty ("path").toString();
    if (path.isEmpty())
        path = juce::File::getCurrentWorkingDirectory()
                   .getChildFile (defaultFileName)
                   .getFullPathName();
    return path;
}

// Derives the crash-protection WAV path for a command's export path: a
// trailing ".json" is swapped for ".wav" (e.g. "pluginlab_scan.json" →
// "pluginlab_scan.wav"); a path without a ".json" suffix gets ".wav"
// appended. The WAV mirrors the captured dry/wet audio (see CaptureBuffer::
// setFlushConfig) so a plugin crash still yields audio.
static juce::File wavPathFor (const juce::String& exportPath)
{
    if (exportPath.endsWith (".json"))
        return juce::File (exportPath).withFileExtension (".wav");
    return juce::File (exportPath + ".wav");
}

// Builds the export context for a measurement/scan: plugin identity and
// latency, session sample rate / block size / parameter snapshot, plus the
// input-source metadata (file source: path/sample-rate/resample/duration;
// noise source: type/seed/duration). Shared verbatim by the measure and
// scan commands.
static Export::Context buildExportContext (juce::AudioPluginInstance* plugin, MeasurementSession& session,
                                           MeasurementSession::Source source, const juce::String& sourceStr)
{
    Export::Context ctx;
    ctx.pluginName = plugin->getName();
    {
        juce::PluginDescription desc;
        plugin->fillInPluginDescription (desc);
        ctx.classId = desc.fileOrIdentifier;
    }
    ctx.latencySamples = plugin->getLatencySamples();
    ctx.sampleRate     = session.getSampleRate();
    ctx.blockSize      = session.getBlockSize();
    ctx.paramSnapshot  = session.getParameterSnapshot();
    ctx.excitation     = session.getFreqExcitation() ? Protocol::Excitation::mls
                                                     : Protocol::Excitation::sweep;

    // Attach the input-source metadata to the export.
    ctx.source.type = sourceStr;
    if (source == MeasurementSession::Source::file)
    {
        ctx.source.filePath         = session.getSourceFilePath();
        ctx.source.sourceSampleRate = session.getSourceSampleRate();
        ctx.source.resampleRatio    = session.getResampleRatio();
        ctx.source.durationSec      = session.getSourceDurationSec();
    }
    else if (source == MeasurementSession::Source::noise)
    {
        ctx.source.noiseType   = (session.getNoiseType() == NoiseGenerator::Type::pink)
                                     ? juce::String ("pink") : juce::String ("white");
        ctx.source.seed        = session.getNoiseSeed();
        ctx.source.durationSec = session.getNoiseDuration();
    }

    return ctx;
}

// Reads a JSON number array (non-empty, all numeric, optionally within
// [min,max]). Returns false when var is not such an array; on success `out`
// holds the parsed values in order. Shared by the dataset scan and
// compression_family blocks (the scan block additionally requires the 0..1
// normalized range).
static bool parseNumberArray (const juce::var& var, std::vector<double>& out,
                              double min = -DBL_MAX, double max = DBL_MAX)
{
    if (! var.isArray() || var.size() == 0)
        return false;

    for (int i = 0; i < var.size(); ++i)
    {
        const auto v = var[i];
        if (! (v.isDouble() || v.isInt() || v.isInt64()))
            return false;
        const double dv = static_cast<double> (v);
        // Issue #34: NaN/Infinity would pass the [min,max] comparison (both
        // compare false) — reject them explicitly.
        if (! std::isfinite (dv) || dv < min || dv > max)
            return false;
        out.push_back (dv);
    }
    return true;
}

// Finds the parameter whose stable id matches, or nullptr when no parameter
// exposes that id. Hosted parameters expose a stable id that survives
// display-name changes; anything else is not a match. Shared by the scan
// command and the dataset scan block.
static juce::AudioProcessorParameter* findParamByStableId (juce::AudioProcessor& processor,
                                                           const juce::String& paramId)
{
    for (auto* candidate : processor.getParameters())
    {
        auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (candidate);
        if (hosted != nullptr && hosted->getParameterID() == paramId)
            return candidate;
    }
    return nullptr;
}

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
// Control commands (issue #42): non-blocking commands served directly on
// the worker thread. The guard chain mirrors the pre-refactor if-chain;
// `cmd` is passed by the router so the branch conditions read exactly as
// before the split.
//==============================================================================

juce::String CommandParser::handleControlCommands (const juce::DynamicObject& obj, const juce::String& cmd)
{
    // --- getScanStatus (计划步骤 5)：插件扫描状态快照。快照+推送双轨中的快照
    // 侧——纯推送漏掉中途连接的客户端，中途连接者用此命令拿当前状态。
    // 命名避开参数扫描（scan）语义。字段：running/done/progress/count/
    // currentFile/blacklisted/hangCount。
    if (cmd == Protocol::Command::getScanStatus)
    {
        if (pluginManager == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin manager")");

        // 快照方法内部加锁（verifier M1）：count 走 KnownPluginList 内部锁，
        // blacklisted 走 knownListGuard，IPC 线程读与扫描/加载线程写互斥。
        const auto s = pluginManager->getScanStatusSnapshot();

        return Protocol::makeResponse (true,
            R"("running":)" + juce::String (s.running ? "true" : "false")
            + R"(,"done":)" + juce::String (s.done ? "true" : "false")
            + R"(,"progress":)" + juce::String (s.progress, 3)
            + R"(,"count":)" + juce::String (s.count)
            + R"(,"blacklisted":)" + juce::String (s.blacklisted)
            + R"(,"hangCount":)" + juce::String (s.hangCount)
            + R"(,"currentFile":")" + escapeJsonString (s.currentFile) + "\"");
    }

    // --- blacklistPlugin (issue #135, #92 path B): register a plugin path
    //     into the persistent blacklist and save the cache immediately —
    //     the same write pair the child onCrash handler uses (Main.cpp).
    //     Register-only: never unloads/kills an in-host instance. Idempotent
    //     (KnownPluginList::addToBlacklist semantics). Served on the worker
    //     like setParam. Note: saveCache() serializes the blacklist without
    //     knownListGuard (JUCE's createXml reads it unlocked — verifier-M1
    //     documents this existing gap; the onCrash handler shares it), so a
    //     concurrent scan-watchdog blacklist write can tear this read.
    if (cmd == Protocol::Command::blacklistPlugin)
    {
        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"path required")");

        if (pluginManager == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin manager")");

        // Bundle-key normalization — same truncation as the child onCrash
        // handler (Main.cpp): JUCE's scan skip is an exact-match on the
        // blacklisted id, and directory-bundle enumeration produces the
        // inner-DLL id, so a verbatim inner-DLL path would not stop a rescan.
        auto key = path;
        const auto contentsIdx = key.indexOf ("\\Contents");
        if (contentsIdx > 0)
            key = key.substring (0, contentsIdx);

        pluginManager->addToBlacklistLocked (key);
        pluginManager->saveCache();

        const auto name = juce::File (path).getFileNameWithoutExtension();
        return Protocol::makeResponse (true,
            R"("blacklisted":true,"name":")" + escapeJsonString (name) + "\"");
    }

    // --- loadPlugin ---
    if (cmd == "loadPlugin")
    {
        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"path required")");

        if (pluginManager == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin manager")");

        auto& knownPlugins = pluginManager->getKnownPlugins();
        auto types = knownPlugins.getTypes();

        // A hit — whichever addressing level found it — dispatches identically:
        // the description is copied, posted to the message thread, and the
        // response answers ok with the display name. (Issue #65: this lambda
        // keeps the original single-level response/callback semantics
        // byte-identical; only the matching rules are extended.)
        const auto dispatchHit = [this] (const juce::PluginDescription& d)
        {
            if (loadPluginCallback)
            {
                auto descCopy = d;
                juce::MessageManager::callAsync ([this, descCopy] { loadPluginCallback (descCopy); });
            }
            return Protocol::makeResponse (true, R"("name":")" + escapeJsonString (d.name) + "\"");
        };

        // Level 1 (unchanged): fileOrIdentifier matches exactly (it is a
        // canonical path/ID); the display name matches case-insensitively so
        // callers can address a plugin by a loosely-cased name.
        // Level 2 (issue #65): the file name without its extension, also
        // case-insensitive — a caller who only knows the installer file name
        // ("Pro-Q 4.vst3") can address the plugin as "Pro-Q 4".
        for (auto& d : types)
        {
            const juce::String fileStem =
                juce::File (d.fileOrIdentifier).getFileNameWithoutExtension();
            if (d.fileOrIdentifier == path || d.name.equalsIgnoreCase (path)
                || fileStem.equalsIgnoreCase (path))
                return dispatchHit (d);
        }

        // Level 3 (issue #65): fuzzy bidirectional substring. A candidate is
        // a plugin whose display name or file stem containsIgnoreCase (path),
        // or whose display name is contained in path (vendor-prefixed queries
        // like "FabFilter Pro-Q 4" hitting display name "Pro-Q 4"). Exactly
        // one candidate loads; several are reported as ambiguous with their
        // display names (the caller then disambiguates); none falls through
        // to the blacklist fallback below.
        {
            juce::StringArray candidates;
            int singleCandidate = -1;
            for (int i = 0; i < types.size(); ++i)
            {
                const auto& d = types[i];
                const juce::String fileStem =
                    juce::File (d.fileOrIdentifier).getFileNameWithoutExtension();
                // The reverse direction guards against empty display names —
                // containsIgnoreCase ("") is true for any path, which would
                // make every nameless plugin a candidate for every request.
                if (d.name.containsIgnoreCase (path) || fileStem.containsIgnoreCase (path)
                    || (! d.name.isEmpty() && path.containsIgnoreCase (d.name)))
                {
                    candidates.add (d.name);
                    singleCandidate = i;
                }
            }

            if (candidates.size() == 1)
                return dispatchHit (types[singleCandidate]);

            if (candidates.size() > 1)
            {
                juce::String candidateList = "[";
                for (int i = 0; i < candidates.size(); ++i)
                {
                    if (i > 0)
                        candidateList += ",";
                    candidateList += "\"" + escapeJsonString (candidates[i]) + "\"";
                }
                candidateList += "]";
                return Protocol::makeResponse (false,
                    R"("error":"ambiguous plugin name","candidates":)" + candidateList);
            }
        }

        // D6 routing gap fix (Spec gap 5): a blacklisted plugin never appears
        // in knownPlugins (the scanner skips it), so the loop above cannot
        // address it — "plugin not found" made the child-host path
        // (Main.cpp loadPluginByDescription blacklist branch) unreachable.
        // Fall back to the persistent blacklist itself: match the request
        // against each entry exactly, or by the entry's file name without its
        // extension, case-insensitively ("Pianoteq 9" <-> "Pianoteq 9.vst3").
        // On a hit a minimal description is synthesized and dispatched through
        // the same loadPluginCallback — the host sees a blacklisted path and
        // routes to the child-measure host instead of loading in-process
        // (B+ decision, ADR-D-6/7).
        {
            const auto blacklist = pluginManager->getBlacklistedFilesSnapshot();
            for (const auto& blacklistedPath : blacklist)
            {
                const juce::File blacklistedFile (blacklistedPath);
                const bool exactHit = blacklistedPath == path;
                const bool nameHit =
                    blacklistedFile.getFileNameWithoutExtension().equalsIgnoreCase (path);
                if (exactHit || nameHit)
                {
                    if (loadPluginCallback)
                    {
                        juce::PluginDescription desc;
                        desc.fileOrIdentifier = blacklistedPath;
                        desc.name = blacklistedFile.getFileNameWithoutExtension();
                        desc.pluginFormatName = "VST3";
                        juce::MessageManager::callAsync ([this, desc] { loadPluginCallback (desc); });
                    }
                    return Protocol::makeResponse (true,
                        R"("name":")" + escapeJsonString (blacklistedFile.getFileNameWithoutExtension())
                        + R"(","blacklisted":true)");
                }
            }
        }
        return Protocol::makeResponse (false, R"("error":"plugin not found")");
    }

    // --- setParam ---
    if (cmd == "setParam")
    {
        // The plugin is dereferenced on this (worker) thread — hold the
        // pointer lock across the whole dereference so a concurrent
        // message-thread swap + destroy (issue #33 D2) can neither tear the
        // pointer nor destroy the instance while it is in use.
        std::lock_guard<std::mutex> lock (pluginLock);

        if (pluginPtr == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin loaded")");

        auto name = obj.getProperty ("name").toString();
        auto paramId = obj.getProperty ("param_id").toString();

        // Issue #41: a missing/string value used to silently coerce to 0.0;
        // issue #34: NaN/Infinity would poison setValueNotifyingHost.
        // Require a finite number within the normalized 0..1 parameter range
        // (the repo's measurement context stores normalized parameters — see
        // getParams and the scan command's 0..1 contract).
        double value = 0.0;
        if (! isFiniteNumber (obj.getProperty ("value"), value))
            return Protocol::makeResponse (false, R"("error":"missing or invalid value")");
        if (value < 0.0 || value > 1.0)
            return Protocol::makeResponse (false, R"#("error":"value out of range (0..1)")#");

        auto& params = pluginPtr->getParameters();

        // Parameter resolution order (documented):
        //   1. param_id (stable hosted-parameter ID) — authoritative when
        //      present. Display names are ambiguous across EQ bands ("Band 1
        //      Gain" / "Band 1 Used" both contain "Band 1"), so an id that
        //      matches nothing returns "parameter not found" rather than
        //      falling back to a name guess (ambiguity lock; mirrors the
        //      scan command's strict id lookup).
        //   2. name match — legacy single pass over getParameters() in order,
        //      first parameter whose display name equals OR contains the given
        //      name wins (== is checked per parameter before contains, but an
        //      earlier contains-hit still beats a later exact hit).
        if (paramId.isNotEmpty())
        {
            for (auto* candidate : params)
            {
                auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (candidate);
                if (hosted != nullptr && hosted->getParameterID() == paramId)
                {
                    candidate->setValueNotifyingHost (static_cast<float> (value));
                    return Protocol::makeResponse (true, R"("param":")" + escapeJsonString (candidate->getName (128))
                                                     + R"(","value":)" + juce::String (value, 4));
                }
            }
            return Protocol::makeResponse (false, R"("error":"parameter not found")");
        }

        for (int i = 0; i < params.size(); ++i)
        {
            auto n = params[i]->getName (128);
            if (n == name || n.contains (name))
            {
                params[i]->setValueNotifyingHost (static_cast<float> (value));
                return Protocol::makeResponse (true, R"("param":")" + escapeJsonString (name)
                                                 + R"(","value":)" + juce::String (value, 4));
            }
        }
        return Protocol::makeResponse (false, R"("error":"parameter not found")");
    }

    // --- getParams ---
    if (cmd == "getParams")
    {
        // Same as setParam: hold the pointer lock across the dereference
        // (issue #33 D2).
        std::lock_guard<std::mutex> lock (pluginLock);

        if (pluginPtr == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin loaded")");

        juce::String data = R"("params":[)";
        auto& params = pluginPtr->getParameters();
        for (int i = 0; i < params.size(); ++i)
        {
            auto p = params[i];
            auto n = p->getName (128);
            auto v = p->getValue();

            // Stable parameter ID, resolved the same way the scan command
            // does (see the "scan" case below): hosted parameters expose a
            // stable ID that survives display-name changes; anything else
            // gets an empty id.
            juce::String paramId;
            if (auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (p))
                paramId = hosted->getParameterID();

            data += R"({"index":)" + juce::String (i)
                  + R"(,"name":")" + escapeJsonString (n)
                  + R"(","value":)" + juce::String (v, 4)
                  + R"(,"param_id":")" + paramId + R"("})";
            if (i < params.size() - 1) data += ",";
        }
        data += "]";
        return Protocol::makeResponse (true, data);
    }

    // --- stop ---
    if (cmd == "stop")
    {
        // Issue #3: the wired callback cancels BOTH the in-process session
        // and the out-of-process child orchestrator (atomic flag sets — safe
        // to call from the pipe read thread while the long command runs on
        // the worker). Falls back to the session-only cancel when unwired.
        if (cancelRequestCallback)
            cancelRequestCallback();
        else if (sessionPtr != nullptr)
            sessionPtr->cancel();
        return Protocol::makeResponse (true);
    }

    // Unreachable — the router dispatches only this family's commands;
    // mirrors the router's "unknown cmd" tail (defensive).
    return Protocol::makeResponse (false, R"("error":"unknown cmd")");
}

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

//==============================================================================
// Timeline commands (issue #42): parameter-automation recording
// (recordTimeline/stopTimeline, non-blocking) and playback (playTimeline,
// blocking — dispatched like measure).
//==============================================================================

juce::String CommandParser::handleTimelineCommands (const juce::DynamicObject& obj, const juce::String& cmd)
{
    // --- recordTimeline ---
    // Non-blocking, events-only parameter automation recording (B2): attach
    // as an AudioProcessorListener and queue every setValueNotifyingHost
    // change (from any thread, C8) with a wall-clock timestamp. No audio is
    // captured — the recorded events are replayed later by playTimeline.
    if (cmd == Protocol::Command::recordTimeline)
    {
        // startRecording attaches a listener to the plugin on this (worker)
        // thread — hold the pointer lock across it (issue #33 D2).
        std::lock_guard<std::mutex> lock (pluginLock);

        if (pluginPtr == nullptr)
            return Protocol::makeResponse (false, R"("error":"no plugin loaded")");

        if (timeline.isRecording())
            return Protocol::makeResponse (false, R"("error":"already recording")");

        timeline.startRecording (pluginPtr);
        return Protocol::makeResponse (true, R"("recording":true)");
    }

    // --- stopTimeline ---
    // Detaches the recorder, writes the recorded events to a timeline JSON
    // file and reports the event count. Shape documented in
    // SPEC.md §10.
    if (cmd == Protocol::Command::stopTimeline)
    {
        if (! timeline.isRecording())
            return Protocol::makeResponse (false, R"("error":"not recording")");

        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"path required")");

        auto events = timeline.stopRecording();

        // Hand-written JSON (project convention: raw string literals +
        // escapeJsonString).
        juce::String timelineJson = R"({"type":"parameter_timeline","events":[)";
        for (size_t i = 0; i < events.size(); ++i)
        {
            timelineJson += R"({"time_ms":)" + juce::String (events[i].timeMs)
                          + R"(,"param_id":")" + escapeJsonString (events[i].paramId)
                          + R"(","value":)" + juce::String (events[i].valueNormalized, 4) + "}";
            if (i + 1 < events.size())
                timelineJson += ",";
        }
        timelineJson += "]}";

        if (! Export::writeToFile (timelineJson, juce::File (path)))
            return Protocol::makeResponse (false, R"("error":"timeline export failed")");

        return Protocol::makeResponse (true,
            R"("timeline_path":")" + escapeJsonString (path) + "\""
            + R"(,"events":)" + juce::String (static_cast<int64_t> (events.size())));
    }

    // --- playTimeline ---
    // Reads a timeline JSON, plays it through the plugin inside a
    // measurement run (per-block automation application) and exports the
    // dry/wet result as a WAV plus a play-result JSON. Blocks exactly like
    // measure (WaitableEvent + callAsync to the message thread).
    if (cmd == Protocol::Command::playTimeline)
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

        // Recording and playback are mutually exclusive: playback applies
        // setValueNotifyingHost per block and the R2 restore would pollute
        // an in-flight recording (both would be captured as events).
        if (timeline.isRecording())
            return Protocol::makeResponse (false, R"("error":"stop recording first")");

        auto path = obj.getProperty ("path").toString();
        if (path.isEmpty())
            return Protocol::makeResponse (false, R"("error":"path required")");

        juce::File timelineFile (path);
        if (! timelineFile.existsAsFile())
            return Protocol::makeResponse (false, R"("error":"file not found")");

        double rate = 1.0;
        if (obj.hasProperty ("rate"))
        {
            // Issue #34: NaN/Infinity bypassed the old `rate <= 0.0` check
            // (both compare false) — require a finite positive rate.
            if (! isFiniteNumber (obj.getProperty ("rate"), rate) || rate <= 0.0)
                return Protocol::makeResponse (false, R"("error":"invalid rate")");
        }

        // --- parse the timeline JSON ---
        auto parsed = juce::JSON::parse (timelineFile.loadFileAsString());
        auto* tlObj = parsed.getDynamicObject();
        if (tlObj == nullptr)
            return Protocol::makeResponse (false, R"("error":"invalid timeline json")");

        auto eventsVar = tlObj->getProperty ("events");
        if (! eventsVar.isArray())
            return Protocol::makeResponse (false, R"("error":"invalid timeline json")");

        std::vector<TimelineEvent> events;
        events.reserve (static_cast<size_t> (eventsVar.size()));
        for (int i = 0; i < eventsVar.size(); ++i)
        {
            auto* evObj = eventsVar[i].getDynamicObject();
            if (evObj == nullptr)
                return Protocol::makeResponse (false, R"("error":"invalid timeline json")");
            TimelineEvent ev;
            // Issue #34 sweep: event values flow into plugin parameters
            // during playback — require finite numbers (time_ms) and
            // normalized 0..1 values, mirroring the setParam/scan
            // validation. A NaN value would poison the parameter the same
            // way setParam used to.
            double timeMs = 0.0, valueNormalized = 0.0;
            if (! isFiniteNumber (evObj->getProperty ("time_ms"), timeMs)
                || ! isFiniteNumber (evObj->getProperty ("value"), valueNormalized)
                || valueNormalized < 0.0 || valueNormalized > 1.0)
                return Protocol::makeResponse (false, R"("error":"invalid timeline json")");
            ev.timeMs = static_cast<int64_t> (timeMs);
            ev.paramId = evObj->getProperty ("param_id").toString();
            ev.valueNormalized = static_cast<float> (valueNormalized);
            events.push_back (ev);
        }

        // Configure the session for a raw signal-source run (frequency-
        // response type; sample rate / block size stay as configured).
        session->setMeasurementType (MeasurementSession::Type::frequencyResponse);
        session->setSource (MeasurementSession::Source::signal);
        session->setFreqExcitation (false);

        // The play-result JSON never overwrites the input timeline file:
        // "tl.json" → "tl_play.json" (sibling name built by hand —
        // withFileExtension would yield "tl._play.json").
        const juce::File playJsonFile = timelineFile.getSiblingFile (
            timelineFile.getFileNameWithoutExtension() + "_play.json");
        const juce::File wavFile = wavPathFor (playJsonFile.getFullPathName());

        // R2: the parameter snapshot happens inside setTimelinePlayback; the
        // session's run() restores the values afterwards.
        session->setTimelinePlayback (std::move (events), rate);

        if (statusCallback)
            juce::MessageManager::callAsync ([this] { statusCallback ("Playing timeline..."); });

        auto runPlayback = [&]() -> juce::String
        {
            if (! session->run())
                return Protocol::makeResponse (false, R"("error":"measurement failed")");

            const bool wavOk = WavExporter::exportTracks (session->getResult().getDryBuffer(),
                                                          session->getResult().getWetBuffer(),
                                                          session->getResult().getSampleRate(),
                                                          wavFile);
            if (! wavOk)
                return Protocol::makeResponse (false, R"("error":"wav export failed")");

            juce::String playJson = juce::String (R"({"type":"parameter_timeline_play")")
                + R"(,"timeline_path":")" + escapeJsonString (path) + "\""
                + R"(,"rate":)" + juce::String (rate, 4)
                + R"(,"samples":)" + juce::String (session->getResult().getNumRecordedSamples())
                + R"(,"sample_rate":)" + juce::String (session->getResult().getSampleRate()) + "}";
            // Issue #40: a failed export write must fail the command (the
            // bool return used to be ignored).
            if (! Export::writeToFile (playJson, playJsonFile))
            {
                CRASH_LOG_ERR ("Export", "timeline play export write failed: "
                               + playJsonFile.getFullPathName());
                return Protocol::makeResponse (false, R"("error":"export write failed")");
            }

            juce::String d = R"("samples":)" + juce::String (session->getResult().getNumRecordedSamples())
                           + R"(,"rate":)" + juce::String (rate, 4)
                           + R"(,"export_path":")" + escapeJsonString (playJsonFile.getFullPathName()) + "\""
                           + R"(,"wav_path":")" + escapeJsonString (wavFile.getFullPathName()) + "\"";
            return Protocol::makeResponse (true, d);
        };

        // Blocking dispatch mirrors the measure command (see
        // dispatchToMessageThread).
        return dispatchToMessageThread (runPlayback);
    }

    // Unreachable — the router dispatches only this family's commands.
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
