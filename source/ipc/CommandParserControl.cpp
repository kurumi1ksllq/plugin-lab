#include "CommandParserShared.h"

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
