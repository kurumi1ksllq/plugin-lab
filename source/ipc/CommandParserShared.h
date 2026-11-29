#pragma once

#include "CommandParser.h"
#include "Protocol.h"
#include "../analysis/Export.h"
#include "../analysis/ChildWavAnalyzer.h"
#include "../analysis/HarmonicAnalysis.h"
#include "../analysis/CompressionCurve.h"
#include "../analysis/GainReduction.h"
#include "../analysis/TimeConstants.h"
#include "../analysis/CompressionFamily.h"
#include "../analysis/HarmonicFamily.h"
#include "../analysis/MeasurementAnalysis.h"
#include "../analysis/WavExporter.h"
#include "../utils/CrashLog.h"

//==============================================================================
// Helpers shared by the CommandParser family handler TUs (issue #115, plan
// option A): the anonymous-namespace block moved out of the pre-split
// CommandParser.cpp unchanged, except that its functions carry `inline`
// instead of `static` so that all six split TUs can use them with internal
// linkage (an anonymous-namespace `static` cannot cross TUs, and an unused
// one would warn in every TU that includes it).
//
// Keep this header out of CommandParser.h: it is an implementation detail of
// the split TUs, not part of the class interface.
//==============================================================================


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
inline bool isFiniteNumber (const juce::var& v, double& out)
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
inline juce::String escapeJsonString (const juce::String& s)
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
inline bool runAndAnalyze (MeasurementSession* session, juce::AudioPluginInstance* plugin,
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
inline juce::String exportResultsToJSON (const MeasurementResults& results, const Export::Context& ctx,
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
inline bool parseSource (const juce::String& sourceStr, MeasurementSession::Source& source)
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
inline juce::String configureSessionSource (MeasurementSession& session, const juce::DynamicObject& obj,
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
inline juce::String resolveExportPath (const juce::DynamicObject& obj, MeasurementSession::Source source,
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
inline juce::File wavPathFor (const juce::String& exportPath)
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
inline Export::Context buildExportContext (juce::AudioPluginInstance* plugin, MeasurementSession& session,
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
inline bool parseNumberArray (const juce::var& var, std::vector<double>& out,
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
inline juce::AudioProcessorParameter* findParamByStableId (juce::AudioProcessor& processor,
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
