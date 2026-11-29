#include "../MainComponent.h"

#ifdef JUCE_WINDOWS
// SetThreadPriority/GetCurrentThread for the scan/load worker priority drop
// (plan step 6). Main.cpp gets these transitively from its crash-handler
// block; this TU is compiled separately now, so it needs its own include
// (issue #114).
#include <windows.h>
#endif

//==============================================================================
// Plugin scan / load thread lifecycle, split out of Main.cpp (issue #114).
// Each function is a MainContentComponent member defined out-of-line; the
// class declaration lives in MainComponent.h. Bodies are verbatim moves:
// member access, thread identity invariants (docs/adr/0004) and the scan
// watchdog semantics are unchanged.
//==============================================================================

void MainContentComponent::timerCallback()
{
    if (! pluginManager->isScanRunning())
    {
        stopTimer();
        return;
    }

    const auto now = juce::Time::getMillisecondCounter();
    if (now - pluginManager->getLastScanProgressTimeMs() > PluginManager::kScanHangTimeoutMs)
    {
        const bool capReached = pluginManager->handleScanHang();
        stopTimer();

        // M3（verifier）：abandon 后补 endScan()——卡死的扫描线程永不执行
        // endScan，否则 PluginManager.scanRunning 恒 true，getScanStatus 快照
        // 失真（running=true 但 UI 已显示 interrupted）。
        pluginManager->endScan();

        // abandon 卡死的扫描线程：绝不 join（与析构同语义）。
        if (scanThread && scanThread->joinable())
            scanThread.release();

        scanRunning = false;
        scanDone = false;
        scanButton->setEnabled (true);
        statusLabel->setText (capReached
            ? "Scan stopped: too many hung plugins (see crash log)"
            : "Scan interrupted: hung plugin blacklisted",
            juce::dontSendNotification);
        CRASH_LOG_WARN ("Watchdog",
            capReached ? "hang cap reached - further scans disabled"
                       : "scan thread abandoned after timeout");
    }
}

void MainContentComponent::scanPlugins()
{
    // scanDone 不再拦截重扫（计划步骤 2）：重扫走增量（cacheIsCurrent 跳过
    // 已最新插件，秒级完成），且步骤 4 的"清除黑名单并重扫"入口依赖可重复扫描。
    if (scanRunning.exchange (true))
        return;

    statusLabel->setText ("Scanning VST3 plugins...", juce::dontSendNotification);
    scanButton->setEnabled (false);

    // Reap the previous scan thread (gated: it already completed — a hung
    // scan would still hold scanRunning=true and the gate would have
    // returned above), then spawn a fresh dedicated one-shot thread.
    if (scanThread && scanThread->joinable())
        scanThread->join();

    const int generation = ++scanGeneration;
    scanOutcome = std::make_shared<ScanOutcome>();
    auto pm = pluginManager;
    auto alive = scanAlive;
    auto out = scanOutcome;

    // Completion is delivered via the message thread where the alive check
    // is serialized with the destructor — a late callback from an abandoned
    // thread never touches destroyed members. The generation check discards
    // stale callbacks if a newer scan has been started.
    auto notify = [alive, out, this, generation]
    {
        if (! alive->load() || scanGeneration.load() != generation)
            return;

        stopTimer();   // 看门狗：扫描正常完成，停止轮询

        scanDone = out->done.load();
        scanRunning = false;
        {
            std::lock_guard<std::mutex> lock (listLock);
            scannedCount = pluginManager->getKnownPlugins().getNumTypes();
        }
        scanUpdatePending = true;
        triggerAsyncUpdate();
    };

    scanThread = std::make_unique<std::thread> ([pm, out, notify]() mutable
    {
#ifdef JUCE_WINDOWS
        // 后台扫描线程降优先级（步骤 6 启动卡顿修复）：插件 DLL 初始化可能
        // CPU 密集（UA 系列等，实测单插件峰值多核满载），普通优先级会与用户
        // 前台操作抢占 CPU 导致整机卡顿。降为 BELOW_NORMAL 后扫描让位于前台。
        ::SetThreadPriority (::GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        bool ok = true;
        try
        {
            CRASH_LOG_INFO ("Scan start", {});
            pm->scanSystemDirectories();
            CRASH_LOG_INFO ("Scan done", {});
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Scan thread", "exception caught");
            ok = false;
        }

        out->done = ok;
        out->ready = true;
        juce::MessageManager::callAsync (notify);
    });

    // 看门狗（计划步骤 4）：扫描期间每 500ms 轮询进度，无进展超时则按挂起处理。
    startTimer (500);
}

void MainContentComponent::loadPluginByDescription (const juce::PluginDescription& desc)
{
    // Issue #33 D1: a measurement/scan/playback run executes on the
    // message thread and yields the message loop per block, so load
    // events (row click, IPC loadPlugin) CAN arrive mid-job. Loading
    // swaps the plugin instance the sweep is processing (openEditorWindowFor
    // destroys the current one) — a use-after-free. Refuse while a run
    // is in flight.
    if (measurementSession != nullptr && measurementSession->isRunning())
    {
        statusLabel->setText ("Busy - measurement in progress",
                              juce::dontSendNotification);
        CRASH_LOG_WARN ("Load refused", "measurement in progress");
        return;
    }

    if (loadingRunning.exchange (true))
        return;

    // Block D (D6): re-bind the child-measure orchestrator to this
    // plugin. The routing callback carries no plugin context (the
    // ChildMeasureRequest has no path field), so the orchestrator — whose
    // constructor fixes the path forwarded to the child's load command —
    // is rebuilt per load. Cheap: no process spawn happens here, run()
    // spawns per measurement. The guarded copy serves the onCrash
    // blacklist write (reader thread reads it).
    {
        std::lock_guard<std::mutex> lock (childPluginPathLock);
        childPluginPath = desc.fileOrIdentifier;
    }
    if (childCoordinator)
        childMeasureOrchestrator = std::make_unique<ChildMeasureOrchestrator> (
            childCoordinator.get(), desc.fileOrIdentifier);

    // Block D (D6, Spec-gap fix): a path-blacklisted plugin is NEVER
    // loaded in the host (B+ decision — it is a host-killer candidate,
    // loadPlugin only blocks by name at PluginManager.cpp:443). We still
    // bind the orchestrator above so a subsequent measure command routes
    // to the child, but skip the in-process load thread entirely. The
    // command parser learns the target path so measure can route with no
    // host plugin instance.
    if (pluginManager->isBlacklistedPath (desc.fileOrIdentifier))
    {
        commandParser->setChildMeasurePath (desc.fileOrIdentifier);
        loadingRunning.store (false);
        statusLabel->setText ("Blacklisted — child-hosted: " + desc.name,
                              juce::dontSendNotification);
        CRASH_LOG_INFO ("Blacklisted plugin routed to child", desc.name);
        return;
    }

    juce::String safeName = desc.name;
    CRASH_LOG_INFO ("Loading", safeName);
    statusLabel->setText ("Loading: " + safeName + "...", juce::dontSendNotification);

    constexpr double sr = 48000.0;
    constexpr int bs = 512;

    // Reap the previous load thread (gated by loadingRunning — it already
    // completed), then spawn a fresh dedicated one-shot thread.
    if (loadThread && loadThread->joinable())
        loadThread->join();

    const int generation = ++loadGeneration;
    loadOutcome = std::make_shared<LoadOutcome>();
    auto pm = pluginManager;
    auto alive = loadAlive;
    auto out = loadOutcome;

    auto notify = [alive, out, this, generation]
    {
        if (! alive->load() || loadGeneration.load() != generation)
            return;

        pendingInstance = std::move (out->instance);
        pendingName = out->name;
        loadUpdatePending = true;
        triggerAsyncUpdate();
    };

    loadThread = std::make_unique<std::thread> ([pm, desc, safeName, sr, bs, out, notify]() mutable
    {
#ifdef JUCE_WINDOWS
        // 同扫描线程：插件构造可能 CPU 密集/耗时，降优先级避免抢占用户前台。
        ::SetThreadPriority (::GetCurrentThread (), THREAD_PRIORITY_BELOW_NORMAL);
#endif
        try
        {
            auto instance = pm->loadPlugin (desc, sr, bs);
            out->instance = std::move (instance);
            out->name = safeName;
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Load thread", "exception caught for " + safeName);
            out->instance.reset();      // nullptr → openEditorWindowFor shows failure
            out->name = safeName;
        }

        out->ready = true;
        juce::MessageManager::callAsync (notify);
    });
}

void MainContentComponent::loadPlugin (int index)
{
    // Copy the description under the lock so the scan thread can't invalidate
    // it between lookup and copy (use-after-free).
    juce::PluginDescription descCopy;
    if (! getPluginDescription (index, descCopy))
        return;
    loadPluginByDescription (descCopy);
}

void MainContentComponent::unloadCurrentPlugin()
{
    // ~PluginEditorWindow → clearContentComponent → delete editor →
    // VST3 wrapper destroys view + calls editorBeingDeleted → instance
    // destructor runs (all on message thread).
    if (editorWindow)
        editorWindow.reset();
}

void MainContentComponent::fillScanParamCombo (juce::AudioPluginInstance* inst)
{
    scanParamCombo->clear();
    scanParamIds.clear();

    if (inst == nullptr)
    {
        scanParamCombo->setEnabled (false);
        return;
    }

    auto& params = inst->getParameters();
    for (int i = 0; i < params.size(); ++i)
    {
        auto* hosted = dynamic_cast<juce::HostedAudioProcessorParameter*> (params[i]);
        scanParamIds.push_back (hosted != nullptr
                                    ? hosted->getParameterID()
                                    : juce::String (i));
        scanParamCombo->addItem (params[i]->getName (128), i + 1);
    }

    if (scanParamCombo->getNumItems() > 0)
    {
        scanParamCombo->setSelectedId (1);
        scanParamCombo->setEnabled (true);
    }
}

void MainContentComponent::startScan()
{
    if (! pluginLoaded || scanParamCombo->getSelectedId() <= 0)
    {
        statusLabel->setText ("Load a plugin first", juce::dontSendNotification);
        return;
    }

    // Re-entry guard (shared with measurements — both run synchronously
    // on the message thread and must never overlap).
    if (measurementInProgress || scanInProgress)
        return;

    const auto sourceStr = selectedSourceString();

    // Source-specific prerequisites (same as the measure flow).
    if (sourceStr == juce::String (Protocol::Source::file)
        && ! selectedFile.existsAsFile())
    {
        statusLabel->setText ("Choose an audio file first", juce::dontSendNotification);
        return;
    }

    // Parse the comma-separated normalized values.
    std::vector<float> values;
    if (! parseScanValues (scanValuesBox->getText(), values))
    {
        statusLabel->setText ("Scan failed: invalid values (0..1)",
                              juce::dontSendNotification);
        return;
    }

    scanInProgress = true;
    measurementInProgress = true;
    scanRunButton->setEnabled (false);
    stopScanButton->setEnabled (true);
    measureFreqButton->setEnabled (false);
    measureHarmonicButton->setEnabled (false);
    measureCompressionButton->setEnabled (false);
    measureGRButton->setEnabled (false);
    measureStereoButton->setEnabled (false);
    scanProgressLabel->setText ("", juce::dontSendNotification);
    statusLabel->setText ("Scanning...", juce::dontSendNotification);
    updateScanEstimate();

    const auto paramId = scanParamIds[static_cast<size_t> (scanParamCombo->getSelectedId() - 1)];

    // Build the scan command with the same source fields as measure.
    // NOTE: paramId comes from the plugin and must be JSON-escaped —
    // String::quoted() only wraps in quotes and breaks on embedded
    // quotes/backslashes, so use JSON::toString (same as the file path).
    juce::String json = R"({"cmd":"scan","type":")" + currentMeasureType
                      + R"(","param_id":)" + juce::JSON::toString (paramId)
                      + R"(,"values":[)";
    for (size_t i = 0; i < values.size(); ++i)
    {
        if (i > 0) json += ",";
        json += juce::String (values[i], 4);
    }
    json += R"(],"source":")" + sourceStr + R"(")";
    if (sourceStr == juce::String (Protocol::Source::file))
        json += R"(,"path":)" + juce::JSON::toString (selectedFile.getFullPathName());
    else if (sourceStr == juce::String (Protocol::Source::noise))
    {
        const double duration = noiseDurationBox->getText().getDoubleValue();
        if (duration > 0.0)
            json += R"(,"duration":)" + juce::String (duration);
    }
    json += "}";

    lastScanType = currentMeasureType;

    // Synchronous on the message thread (no IPC involved from the GUI).
    auto response = commandParser->handleCommand (json);

    // Surface errors. Success is reported by handleAsyncUpdate once the
    // scan result has been rendered; on failure the completion callback
    // never fires, so re-arm the guards and buttons here.
    // (Same dangling-temporary guard as startMeasurement — read the JSON
    //  through a persistent local, never a temporary var.)
    const auto responseVar = juce::JSON::parse (response);
    if (auto* obj = responseVar.getDynamicObject())
    {
        if (! (bool) obj->getProperty (Protocol::Status::ok))
        {
            measurementInProgress = false;
            scanInProgress = false;
            scanRunButton->setEnabled (true);
            stopScanButton->setEnabled (false);
            measureFreqButton->setEnabled (true);
            measureHarmonicButton->setEnabled (true);
            measureCompressionButton->setEnabled (true);
            measureGRButton->setEnabled (true);
            measureStereoButton->setEnabled (true);
            statusLabel->setText ("Scan failed: "
                + obj->getProperty (Protocol::Status::error).toString(),
                juce::dontSendNotification);
        }
    }
}

bool MainContentComponent::parseScanValues (const juce::String& text, std::vector<float>& out) const
{
    out.clear();

    auto tokens = juce::StringArray::fromTokens (text, ",", "");
    for (const auto& token : tokens)
    {
        const auto trimmed = token.trim();
        if (trimmed.isEmpty())
            continue;

        const double v = trimmed.getDoubleValue();
        if (v < 0.0 || v > 1.0)
            return false;

        out.push_back (static_cast<float> (v));
    }

    return ! out.empty();
}

void MainContentComponent::updateScanEstimate()
{
    std::vector<float> values;
    const int numValues = parseScanValues (scanValuesBox->getText(), values)
                              ? static_cast<int> (values.size()) : 0;
    const double totalSeconds = static_cast<double> (numValues)
                                * estimateSecondsPerRound();
    scanEstimateLabel->setText ("≈ " + juce::String (juce::roundToInt (totalSeconds))
                                + " s", juce::dontSendNotification);
}

double MainContentComponent::estimateSecondsPerRound() const
{
    switch (selectedSource())
    {
        case MeasurementSession::Source::noise:
            return juce::jmax (0.5, noiseDurationBox->getText().getDoubleValue());
        case MeasurementSession::Source::dynamic:
            return 2.0;
        case MeasurementSession::Source::file:
            return 5.0;  // input-file duration unknown — assume typical
        case MeasurementSession::Source::signal:
            break;
    }

    if (currentMeasureType == juce::String (Protocol::MeasureType::harmonic))
        return 3.0;
    if (currentMeasureType == juce::String (Protocol::MeasureType::compression))
        return 2.0;
    return 5.0;  // frequency-response sine sweep
}
