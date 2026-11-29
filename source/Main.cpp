#include "MainComponent.h"


//==============================================================================
// Windows crash handler: writes minidump + diagnostics, then terminates.
#ifdef JUCE_WINDOWS
#include <windows.h>
#include <dbghelp.h>
#pragma comment(lib, "dbghelp.lib")

static LONG CALLBACK crashFilter (EXCEPTION_POINTERS* ep)
{
    auto code = ep->ExceptionRecord->ExceptionCode;
    auto addr = ep->ExceptionRecord->ExceptionAddress;

    CrashLog::write (CrashLog::Error, "UNHANDLED CRASH",
        "code=0x" + juce::String::toHexString ((int) code)
        + " addr=" + juce::String::toHexString ((uint64_t) addr));

    // Write a minidump for post-mortem analysis
    auto dumpPath = juce::File::getSpecialLocation (
        juce::File::SpecialLocationType::tempDirectory)
        .getChildFile ("pluginlab_crash.dmp");

    HANDLE hFile = CreateFileA (dumpPath.getFullPathName().toRawUTF8(),
                                GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile != INVALID_HANDLE_VALUE)
    {
        MINIDUMP_EXCEPTION_INFORMATION mei {};
        mei.ThreadId = GetCurrentThreadId();
        mei.ExceptionPointers = ep;
        mei.ClientPointers = TRUE;

        MiniDumpWriteDump (GetCurrentProcess(), GetCurrentProcessId(),
                           hFile, MiniDumpNormal, &mei, nullptr, nullptr);
        CloseHandle (hFile);
    }

    return EXCEPTION_CONTINUE_SEARCH;
}

struct CrashFilterInstaller
{
    CrashFilterInstaller() { SetUnhandledExceptionFilter (crashFilter); }
} crashFilterInstaller;
#endif

//==============================================================================
// Block D (out-of-process VST3 host): locate the PluginHostChild executable.
// Root CMakeLists.txt copies the helper exe next to Plugin Lab.exe via a
// POST_BUILD step (VST3Scanner precedent, tools/CMakeLists.txt); the
// build-tree discovery below (<build>/PluginHostChild_artefacts/<config>/
// PluginHostChild.exe — both the multi-config MSVC and single-config Ninja
// layouts) covers development runs from the build tree.
static juce::File locateChildHostExe()
{
    const auto exeDir = juce::File::getSpecialLocation (juce::File::currentExecutableFile)
                            .getParentDirectory();

    // 1. Sibling of the main exe — matches the POST_BUILD deployment layout
    //    (root CMakeLists.txt copies PluginHostChild.exe there).
    const auto sibling = exeDir.getChildFile ("PluginHostChild.exe");
    if (sibling.existsAsFile())
        return sibling;

    // 2. Build-tree discovery: walk up to the build root and look for
    //    PluginHostChild_artefacts/ (multi-config MSVC: exe inside a <config>/
    //    subdir; single-config Ninja: exe directly inside).
    for (auto dir = exeDir; ! dir.isRoot(); dir = dir.getParentDirectory())
    {
        const auto artefacts = dir.getChildFile ("PluginHostChild_artefacts");
        if (! artefacts.isDirectory())
            continue;

        for (auto& config : artefacts.findChildFiles (juce::File::findDirectories, false))
        {
            const auto candidate = config.getChildFile ("PluginHostChild.exe");
            if (candidate.existsAsFile())
                return candidate;
        }

        const auto direct = artefacts.getChildFile ("PluginHostChild.exe");
        if (direct.existsAsFile())
            return direct;
    }

    return {};
}

//==============================================================================

//==============================================================================
// MainContentComponent implementation, split out of the class body (issue
// #114). The declaration lives in ui/MainComponent.h; the measurement
// renderers and the scan/load thread lifecycle live in
// MainComponentRenderers.cpp and MainComponentScanLoad.cpp.
//==============================================================================

MainContentComponent::MainContentComponent()
{
    CRASH_LOG_INFO ("App start", "Plugin Lab");

    pluginListBox.reset (new juce::ListBox ("Plugins", this));
    addAndMakeVisible (pluginListBox.get());

    statusLabel.reset (new juce::Label ("Status", "Ready"));
    statusLabel->setFont (juce::FontOptions (13.0f));
    addAndMakeVisible (statusLabel.get());

    scanButton.reset (new juce::TextButton ("Scan VST3"));
    scanButton->onClick = [this] { scanPlugins(); };
    addAndMakeVisible (scanButton.get());

    // 清除黑名单并全量重扫入口（计划步骤 4，风险 R4/R7）：一次挂起/崩溃被
    // 黑名单的插件可能已被修复——此按钮清空黑名单（含缓存持久化）后重扫。
    clearBlacklistButton.reset (new juce::TextButton ("Clear BL"));
    clearBlacklistButton->onClick = [this]
    {
        pluginManager->clearBlacklist();
        statusLabel->setText ("Blacklist cleared - rescanning", juce::dontSendNotification);
        scanPlugins();
    };
    addAndMakeVisible (clearBlacklistButton.get());

    // Right-panel frequency-response plots (magnitude on top, phase below).
    magPlot.reset (new PlotWidget());
    magPlot->setAxisLabels ("Frequency (Hz)", "Magnitude (dB)");
    magPlot->setXAxisLog (true);
    magPlot->setAutoFitY (true);
    addAndMakeVisible (magPlot.get());

    phasePlot.reset (new PlotWidget());
    phasePlot->setAxisLabels ("Frequency (Hz)", "Phase (degrees)");
    phasePlot->setXAxisLog (true);
    phasePlot->setAutoFitY (true);
    addAndMakeVisible (phasePlot.get());

    // GR header (T4.4): GR_dB(t) timeline for dynamic/file sources.
    // Visible only while the GR measurement type is selected; shows the
    // partial timeline live during the sweep and the full timeline on
    // completion.
    grPlot.reset (new PlotWidget());
    grPlot->setAxisLabels ("Time (s)", "Gain Reduction (dB)");
    grPlot->setXAxisLog (false);
    grPlot->setAutoFitY (true);
    addAndMakeVisible (grPlot.get());
    // addAndMakeVisible forces setVisible(true) — the hide must come after adding.
    grPlot->setVisible (false);

    // stereo_width plot (issue #104 / ADR-0003): width dB + correlation vs
    // frequency (log X). Visible only while the stereo_width type is
    // selected; it shares the header strip with the GR plot.
    stereoPlot.reset (new PlotWidget());
    stereoPlot->setAxisLabels ("Frequency (Hz)", "Width (dB)");
    stereoPlot->setXAxisLog (true);
    stereoPlot->setAutoFitY (true);
    addAndMakeVisible (stereoPlot.get());
    stereoPlot->setVisible (false);

    // Measurement control row (right panel, above the plots).
    // All five measurement types are wired end-to-end (freq, harmonic,
    // compression, GR timeline, stereo width) — rendered in
    // handleAsyncUpdate.
    measureFreqButton.reset (new juce::TextButton ("Freq Response"));
    measureFreqButton->onClick = [this]
    {
        currentMeasureType = juce::String (Protocol::MeasureType::freq);
        updateScanEstimate();
        updateGRPlotVisibility();
        startMeasurement (currentMeasureType);
    };
    addAndMakeVisible (measureFreqButton.get());

    measureHarmonicButton.reset (new juce::TextButton ("Harmonic"));
    measureHarmonicButton->onClick = [this]
    {
        currentMeasureType = juce::String (Protocol::MeasureType::harmonic);
        updateScanEstimate();
        updateGRPlotVisibility();
        startMeasurement (currentMeasureType);
    };
    addAndMakeVisible (measureHarmonicButton.get());

    measureCompressionButton.reset (new juce::TextButton ("Compression"));
    measureCompressionButton->onClick = [this]
    {
        currentMeasureType = juce::String (Protocol::MeasureType::compression);
        updateScanEstimate();
        updateGRPlotVisibility();
        startMeasurement (currentMeasureType);
    };
    addAndMakeVisible (measureCompressionButton.get());

    // GR timeline (T4.4): gain reduction over time for dynamic/file
    // sources — the GR header plot shows it live while measuring.
    measureGRButton.reset (new juce::TextButton ("GR"));
    measureGRButton->onClick = [this]
    {
        currentMeasureType = juce::String (Protocol::MeasureType::grTimeline);
        updateScanEstimate();
        updateGRPlotVisibility();
        startMeasurement (currentMeasureType);
    };
    addAndMakeVisible (measureGRButton.get());

    // Stereo width (issue #104): MidSide dual excitation -> width_db /
    // correlation curves in the header plot.
    measureStereoButton.reset (new juce::TextButton ("Stereo"));
    measureStereoButton->onClick = [this]
    {
        currentMeasureType = juce::String (Protocol::MeasureType::stereoWidth);
        updateScanEstimate();
        updateGRPlotVisibility();
        startMeasurement (currentMeasureType);
    };
    addAndMakeVisible (measureStereoButton.get());

    // Input source selector (signal | file | noise | dynamic). The source
    // decides which signal is generated; non-signal sources are captured
    // raw, except the GR timeline analysis (dynamic/file, T4.4).
    sourceCombo.reset (new juce::ComboBox ("Source"));
    sourceCombo->addItem ("Signal", 1);
    sourceCombo->addItem ("File", 2);
    sourceCombo->addItem ("Noise", 3);
    sourceCombo->addItem ("Dynamic", 4);
    sourceCombo->setSelectedId (1);
    sourceCombo->onChange = [this]
    {
        updateSourceControls();
        updateGRPlotVisibility();
        clearMeasurementDisplay();
    };
    addAndMakeVisible (sourceCombo.get());

    // File source: input-file picker (only visible for the file source).
    chooseFileButton.reset (new juce::TextButton ("Choose WAV..."));
    chooseFileButton->onClick = [this] { chooseAudioFile(); };
    chooseFileButton->setVisible (false);
    addAndMakeVisible (chooseFileButton.get());

    // Noise source: duration entry (only visible for the noise source).
    noiseDurationLabel.reset (new juce::Label ("NoiseDuration", "Duration:"));
    noiseDurationLabel->setFont (juce::FontOptions (12.0f));
    noiseDurationLabel->setJustificationType (juce::Justification::centredRight);
    noiseDurationLabel->setVisible (false);
    addAndMakeVisible (noiseDurationLabel.get());

    noiseDurationBox.reset (new juce::TextEditor ("NoiseDurationBox"));
    noiseDurationBox->setText ("2.0");
    noiseDurationBox->setVisible (false);
    addAndMakeVisible (noiseDurationBox.get());

    // Parameter-scan panel (right panel, row 3): sweep one plugin
    // parameter across the values listed in the editor — one measurement
    // round per value (T3.3).
    scanParamCombo.reset (new juce::ComboBox ("ScanParam"));
    scanParamCombo->setEnabled (false);  // filled when a plugin is loaded
    addAndMakeVisible (scanParamCombo.get());

    scanValuesBox.reset (new juce::TextEditor ("ScanValues"));
    scanValuesBox->setText ("0.0,0.25,0.5,0.75,1.0");
    scanValuesBox->onTextChange = [this] { updateScanEstimate(); };
    addAndMakeVisible (scanValuesBox.get());

    scanEstimateLabel.reset (new juce::Label ("ScanEstimate", "≈ -- s"));
    scanEstimateLabel->setFont (juce::FontOptions (12.0f));
    addAndMakeVisible (scanEstimateLabel.get());

    scanRunButton.reset (new juce::TextButton ("Scan"));
    scanRunButton->onClick = [this] { startScan(); };
    addAndMakeVisible (scanRunButton.get());

    stopScanButton.reset (new juce::TextButton ("Stop"));
    stopScanButton->onClick = [this]
    {
        // The scan runs synchronously on the message thread; SweepRunner
        // yields the loop per block so this click is processed mid-scan.
        // Route through the same path as the IPC "stop" command (issue
        // #3): its cancel callback cancels BOTH the in-process session
        // and the out-of-process child orchestrator. Cancelling the
        // session directly would leave a child measurement running while
        // the GUI shows it stopped (issue #44). The stop handler is a
        // non-blocking atomic-flag set — safe on the message thread.
        if (commandParser != nullptr)
            commandParser->handleCommand (R"({"cmd":"stop"})");
    };
    stopScanButton->setEnabled (false);
    addAndMakeVisible (stopScanButton.get());

    scanProgressLabel.reset (new juce::Label ("ScanProgress", ""));
    scanProgressLabel->setFont (juce::FontOptions (12.0f));
    addAndMakeVisible (scanProgressLabel.get());

    // Timeline record/playback panel (B3): Record/Stop/Play drive the same
    // recordTimeline/stopTimeline/playTimeline commands as the IPC pipe.
    // The progress bar shows an indeterminate spinner while recording and
    // an elapsed-time estimate during playback.
    recordButton.reset (new juce::TextButton ("Record"));
    recordButton->onClick = [this] { startTimelineRecording(); };
    addAndMakeVisible (recordButton.get());

    stopButton.reset (new juce::TextButton ("Stop TL"));
    stopButton->onClick = [this] { stopTimelineRecording(); };
    addAndMakeVisible (stopButton.get());

    playButton.reset (new juce::TextButton ("Play"));
    playButton->onClick = [this] { playTimeline(); };
    addAndMakeVisible (playButton.get());

    timelineProgress.reset (new juce::ProgressBar (timelineProgressValue));
    addAndMakeVisible (timelineProgress.get());

    // Issue #66: drive the timeline button enable states at construction
    // (no plugin loaded → Record/Play/Stop TL start disabled). Previously
    // setTimelineButtons() only ran at the end of the three timeline
    // actions, so the buttons stayed enabled (JUCE default) until the
    // first Record/Stop/Play interaction.
    setTimelineButtons();

    pluginManager = std::make_shared<PluginManager>();
    scanAlive = std::make_shared<std::atomic<bool>> (true);
    loadAlive = std::make_shared<std::atomic<bool>> (true);

    // 增量 UI 刷新（计划步骤 2）：KnownPluginList : ChangeBroadcaster，每个
    // 新插件 addType 发一次 change；内部 AsyncUpdater 自动投递消息线程并合并
    // （≤50ms 天然节流），回调里 updateContent 即可让插件逐条出现，无需手写
    // 转发。退订见析构（必须先于成员析构）。
    pluginManager->getKnownPlugins().addChangeListener (this);

    // --- IPC pipeline setup ---
    measurementSession = std::make_unique<MeasurementSession>();
    measurementSession->setSampleRate (48000.0);
    measurementSession->setBlockSize (512);

    // T4.4 live GR header: accumulate the dry/wet blocks streamed by
    // SweepRunner and refresh the partial GR timeline at most every
    // 50 ms while a GR measurement runs. Runs on the message thread
    // (both the GUI and IPC paths execute measurements there).
    measurementSession->setBlockCallback ([this] (float,
                                                   const juce::AudioBuffer<float>& dryBlock,
                                                   const juce::AudioBuffer<float>& wetBlock)
    {
        if (! grLiveActive)
            return;

        appendLiveBlock (liveDry, dryBlock);
        appendLiveBlock (liveWet, wetBlock);

        const auto now = juce::Time::getMillisecondCounter();
        if (now - lastGRUpdateMs < 50)
            return;
        lastGRUpdateMs = now;

        updateLiveGR();
    });

    // Issue #2: playback progress — the GUI shows the current automation
    // event index on the timeline progress bar (throttled ~50 ms, the
    // final event always shows), and the IPC path pushes a progress line
    // through the pipe server. Fires on the message thread (both the GUI
    // and IPC paths run the measurement there). emitLine only writes
    // while the pipe worker serves a command, so a GUI-triggered play
    // never pushes to a pipe.
    measurementSession->setPlaybackProgressCallback ([this] (int eventIndex, int eventTotal, int64_t)
    {
        const auto now = juce::Time::getMillisecondCounter();
        if (eventIndex < eventTotal && now - lastTimelineProgressMs < 50)
            return;
        lastTimelineProgressMs = now;

        timelineProgressValue = (eventTotal > 0) ? (double) eventIndex / (double) eventTotal : 0.0;
        timelineProgress->setTextToDisplay ("事件 " + juce::String (eventIndex)
                                            + "/" + juce::String (eventTotal));

        if (pipeServer != nullptr)
        {
            const float fraction = (eventTotal > 0)
                                       ? (float) eventIndex / (float) eventTotal : 0.0f;
            pipeServer->emitLine (Protocol::makeProgress (fraction,
                R"("event_index":)" + juce::String (eventIndex)
                + R"(,"event_total":)" + juce::String (eventTotal)));
        }
    });

    commandParser = std::make_unique<CommandParser>();
    commandParser->setPluginManager (pluginManager.get());
    commandParser->setSession (measurementSession.get());
    commandParser->setLoadPluginCallback ([this] (const juce::PluginDescription& d)
    {
        loadPluginByDescription (d);
    });
    commandParser->setStatusCallback ([this] (const juce::String& s)
    {
        // Scan round progress goes to the scan progress label; everything
        // else updates the main status bar.
        if (s.startsWith ("scan round"))
            scanProgressLabel->setText (s, juce::dontSendNotification);
        else
            statusLabel->setText (s, juce::dontSendNotification);
    });
    commandParser->setMeasurementCompleteCallback ([this] (const MeasurementResults& r)
    {
        measurementResult = r;
        hasMeasurement = true;
        triggerAsyncUpdate();
    });
    commandParser->setScanCompleteCallback ([this] (const ScanEngine::ScanResult& r)
    {
        lastScanResult = r;
        paramScanUpdatePending = true;
        triggerAsyncUpdate();
    });

    // --- Out-of-process measurement (block D, D6) ---
    // Blacklisted plugins (known host-killers, e.g. the Pianoteq family)
    // are measured in the PluginHostChild subprocess — never loaded in
    // this process (design Q1 B+ / ADR-D-7). The coordinator owns the
    // child lifecycle + heartbeat watchdog; the orchestrator owns the D3
    // crash-recovery sequence (restart + crash gate). The host stays the
    // blacklist's only writer (design Q3): a child crash is recorded here.
    const auto childExe = locateChildHostExe();
    if (! childExe.existsAsFile())
        CRASH_LOG_WARN ("PluginHostChild exe not found",
            "child measurement will fail until PluginHostChild.exe is deployed "
            "next to Plugin Lab.exe (VST3Scanner precedent)");
    childCoordinator = std::make_unique<PluginHostChildCoordinator> (childExe.getFullPathName());
    childAlive = std::make_shared<std::atomic<bool>> (true);

    // onCrash fires on the coordinator's internal reader thread: the
    // blacklist write + CrashLog are thread-safe here (addToBlacklistLocked
    // is mutex-guarded, saveCache is the same atomic write the scan/load
    // threads use) and run directly; the status-label hop goes through
    // callAsync to the message thread, alive-guarded (childAlive, same
    // pattern as scanAlive/loadAlive) because the reader may outlive the
    // component. The D3 restart is NOT done here — the orchestrator's
    // run() performs it from the message thread (the coordinator refuses
    // restart() from inside onCrash by design).
    childCoordinator->setOnCrash ([this, alive = childAlive, pm = pluginManager]
                                  (const juce::String& detail)
    {
        // Bundle-key normalization — same template as PluginManager's
        // load-timeout blacklist path (PluginManager::loadPlugin): the
        // inner-DLL path never matches scan enumeration, the bundle path
        // does.
        juce::String key;
        {
            std::lock_guard<std::mutex> lock (childPluginPathLock);
            key = childPluginPath;
        }
        const auto contentsIdx = key.indexOf ("\\Contents");
        if (contentsIdx > 0)
            key = key.substring (0, contentsIdx);

        if (pm && key.isNotEmpty())
        {
            pm->addToBlacklistLocked (key);
            pm->saveCache();          // 立即持久化——重启后不再重试同一杀手
        }
        CRASH_LOG_WARN ("Child process crash", detail);

        juce::MessageManager::callAsync ([alive, this, detail]
        {
            if (! alive->load())
                return;               // component is tearing down — never touch GUI
            statusLabel->setText ("Child crash: " + detail + " - blacklisted, retrying",
                                  juce::dontSendNotification);
        });
    });

    // Routing hook (T2): the measure command invokes this for blacklisted
    // plugins. The orchestrator is re-bound to the currently loaded
    // plugin's path in loadPluginByDescription — the contract callback
    // carries no plugin context (ChildMeasureRequest has no path field).
    commandParser->setChildMeasureCallback ([this] (const ChildMeasureContract::ChildMeasureRequest& req)
    {
        if (childMeasureOrchestrator == nullptr)
        {
            ChildMeasureContract::ChildMeasureOutcome outcome;
            outcome.ok = false;
            outcome.error = "child measurement not configured";
            return outcome;
        }
        return childMeasureOrchestrator->run (req);
    });

    // Issue #3: the stop command cancels the in-flight job — both the
    // in-process measurement session and the out-of-process child
    // orchestrator. Runs on the pipe read thread (non-blocking, atomic
    // flag sets only). MeasurementSession::cancel is thread-safe.
    commandParser->setCancelRequestCallback ([this]
    {
        if (measurementSession != nullptr)
            measurementSession->cancel();
        if (childMeasureOrchestrator != nullptr)
            childMeasureOrchestrator->cancel();
    });

    pipeServer = std::make_unique<PipeServer>();
    // Issue #3: control commands are served inline on the pipe thread
    // while long commands run on the worker — without this, stop during
    // a hosted measure would queue behind the measure and stay
    // unreachable. Must be non-blocking, thread-safe paths only.
    pipeServer->setControlCommands ({ Protocol::Command::stop,
                                      Protocol::Command::getScanStatus });
    pipeServer->setCommandHandler ([this] (const juce::String& cmd)
    {
        return commandParser->handleCommand (cmd);
    });
    pipeServer->startup();
    setSize (1400, 850);

    updateScanEstimate();

    // Start initial scan on a background thread
    scanPlugins();
}

MainContentComponent::~MainContentComponent()
{
    // 0. Unsubscribe from KnownPluginList changes FIRST — the scan thread's
    //    addType fires change messages; after this point no callback touches
    //    pluginListBox (must precede every member tear-down, plan step 2).
    if (pluginManager)
        pluginManager->getKnownPlugins().removeChangeListener (this);

    // 1. Cancel any in-progress measurement (returns within 1 block).
    if (measurementSession)
        measurementSession->cancel();

    // 2. Unload current plugin + close editor window (pointer detach
    //    before destroy — issue #33 D2).
    detachCurrentPlugin();

    // 3. Shut down the pipe server (joins IPC thread).
    if (pipeServer)
        pipeServer->shutdown();

    // 3.5. Stop the child host (block D): joins its reader thread so no
    //    onCrash can fire during member teardown. The alive flag goes
    //    false FIRST — a callAsync status hop already queued by the reader
    //    then bails on the message thread. Deliberate stop, never a crash.
    if (childAlive)
        *childAlive = false;
    if (childCoordinator)
        childCoordinator->stop();

    // 4. Mark the message-thread completion lambdas dead, then abandon the
    //    dedicated scan/load threads WITHOUT joining (P0, plan step 0): a
    //    plugin DLL hung in DllMain/InitDll/GetPluginFactory can never be
    //    terminated in-process, and joining it blocks process exit forever.
    //    Each worker only touches state it owns (shared_ptr), and its final
    //    completion lambda runs on the message thread where the alive check
    //    is serialized with this destructor — so an abandoned worker's late
    //    return never touches destroyed members.
    *scanAlive = false;
    *loadAlive = false;

    // Join a worker only if it has already signalled completion; otherwise
    // it is (or may be) stuck inside a plugin DLL — abandon it via release()
    // (never join → no std::terminate). The OS thread keeps running until
    // the DLL returns; its callAsync is then discarded by the message queue.
    // The leaked std::thread object is bounded (≤3/session by the step-4
    // watchdog hang cap) and documented in STATUS.md.
    if (scanThread && scanThread->joinable())
    {
        if (scanOutcome && scanOutcome->ready.load())
            scanThread->join();
        else
            scanThread.release();
    }
    if (loadThread && loadThread->joinable())
    {
        if (loadOutcome && loadOutcome->ready.load())
            loadThread->join();
        else
            loadThread.release();
    }

    // Discard any handleAsyncUpdate that was triggered during job finalisation.
    // cancelPendingUpdate() blocks if the callback is currently in-flight
    // (cannot happen here — both destructor and handleAsyncUpdate run on the
    // message thread, so they are mutually exclusive).
    cancelPendingUpdate();
}

void MainContentComponent::resized()
{
    auto area = getLocalBounds().reduced (6);
    auto leftPanel = area.removeFromLeft (300);
    {
        auto header = leftPanel.removeFromTop (28);
        scanButton->setBounds (header.removeFromRight (75).reduced (2));
        clearBlacklistButton->setBounds (header.removeFromRight (62).reduced (2));
        statusLabel->setBounds (header);
        pluginListBox->setBounds (leftPanel);
    }

    // Right panel: measurement controls on top (source/type row +
    // source-parameter row + scan row), then the magnitude plot (~65%)
    // and phase plot (~35%) below.
    auto plotArea = area;
    auto controls = plotArea.removeFromTop (124).reduced (0, 2);
    {
        const int gap = 6;

        // Row 1: source combo (right) + the four measure buttons.
        auto row1 = controls.removeFromTop (30);
        const int comboW = 110;
        sourceCombo->setBounds (row1.removeFromRight (comboW));
        row1.removeFromRight (gap);
        const int btnW = (row1.getWidth() - 4 * gap) / 5;
        measureFreqButton->setBounds (row1.removeFromLeft (btnW));
        row1.removeFromLeft (gap);
        measureHarmonicButton->setBounds (row1.removeFromLeft (btnW));
        row1.removeFromLeft (gap);
        measureCompressionButton->setBounds (row1.removeFromLeft (btnW));
        row1.removeFromLeft (gap);
        measureGRButton->setBounds (row1.removeFromLeft (btnW));
        row1.removeFromLeft (gap);
        measureStereoButton->setBounds (row1);

        // Row 2: source-specific parameters (file chooser / noise duration).
        controls.removeFromTop (4);
        auto row2 = controls.removeFromTop (26);
        chooseFileButton->setBounds (row2.removeFromLeft (120).reduced (0, 2));
        row2.removeFromLeft (gap);
        noiseDurationLabel->setBounds (row2.removeFromLeft (70).reduced (0, 2));
        noiseDurationBox->setBounds (row2.removeFromLeft (56).reduced (0, 2));

        // Row 3: parameter scan — param combo / values / estimate /
        // Scan + Stop buttons / live round progress.
        controls.removeFromTop (4);
        auto row3 = controls.removeFromTop (26);
        scanParamCombo->setBounds (row3.removeFromLeft (150).reduced (0, 2));
        row3.removeFromLeft (gap);
        scanValuesBox->setBounds (row3.removeFromLeft (170).reduced (0, 2));
        row3.removeFromLeft (gap);
        scanEstimateLabel->setBounds (row3.removeFromLeft (70).reduced (0, 2));
        row3.removeFromLeft (gap);
        scanRunButton->setBounds (row3.removeFromLeft (60).reduced (0, 2));
        row3.removeFromLeft (gap);
        stopScanButton->setBounds (row3.removeFromLeft (56).reduced (0, 2));
        row3.removeFromLeft (gap);
        scanProgressLabel->setBounds (row3);

        // Row 4: timeline record/stop/play buttons + progress bar.
        controls.removeFromTop (4);
        auto row4 = controls.removeFromTop (26);
        recordButton->setBounds (row4.removeFromLeft (70).reduced (0, 2));
        row4.removeFromLeft (gap);
        stopButton->setBounds (row4.removeFromLeft (62).reduced (0, 2));
        row4.removeFromLeft (gap);
        playButton->setBounds (row4.removeFromLeft (60).reduced (0, 2));
        row4.removeFromLeft (gap);
        timelineProgress->setBounds (row4);
    }

    // GR header strip (T4.4): takes the top of the plot area while the
    // GR timeline type is selected; the freq plots shrink below it.
    // The GR and stereo_width headers share the top strip; only one is
    // visible at a time (updateGRPlotVisibility), so the same area serves
    // whichever type is selected.
    juce::Rectangle<int> headerArea;
    const bool headerVisible = grPlot->isVisible() || stereoPlot->isVisible();
    if (headerVisible)
        headerArea = plotArea.removeFromTop (110);

    auto phaseArea = plotArea.removeFromBottom (juce::roundToInt (plotArea.getHeight() * 0.35f));
    magPlot->setBounds (plotArea);
    phasePlot->setBounds (phaseArea);

    if (grPlot->isVisible())
        grPlot->setBounds (headerArea.reduced (0, 2));
    if (stereoPlot->isVisible())
        stereoPlot->setBounds (headerArea.reduced (0, 2));
}

int MainContentComponent::getNumRows()
{
    try
    {
        std::lock_guard<std::mutex> lock (listLock);
        return pluginManager ? pluginManager->getKnownPlugins().getNumTypes() : 0;
    }
    catch (...)
    {
        CRASH_LOG_ERR ("List rows", "exception caught");
        return 0;
    }
}

void MainContentComponent::paintListBoxItem (int row, juce::Graphics& g,
                       int width, int height, bool selected)
{
    juce::String name;
    try
    {
        std::lock_guard<std::mutex> lock (listLock);
        auto& list = pluginManager->getKnownPlugins();
        auto types = list.getTypes();
        if (juce::isPositiveAndBelow (row, types.size()))
            name = types.getReference (row).name;
    }
    catch (...)
    {
        CRASH_LOG_ERR ("List paint", "exception caught");
    }

    g.fillAll (selected ? juce::Colours::darkblue : juce::Colours::transparentBlack);
    g.setColour (juce::Colours::white);
    g.setFont (juce::FontOptions (12.0f));
    g.drawText (name, 4, 0, width - 8, height, juce::Justification::centredLeft);
}

void MainContentComponent::selectedRowsChanged (int row)
{
    try
    {
        if (row >= 0) loadPlugin (row);
    }
    catch (const std::exception& e)
    {
        CRASH_LOG_ERR ("Row selected", juce::String ("exception: ") + e.what());
    }
    catch (...)
    {
        CRASH_LOG_ERR ("Row selected", "unknown exception caught");
    }
}

void MainContentComponent::changeListenerCallback (juce::ChangeBroadcaster*)
{
    try
    {
        // 节流（未响应修复）：addType 每插件触发一次 change；Debug 下每次
        // updateContent+repaint 开销大，扫描期逐插件刷新会淹没消息线程
        // （用户操作排队 → Windows 判"未响应"）。经 AsyncUpdater 合并
        // （≤50ms 一次刷新），扫描期消息线程负担降一个数量级。
        pluginListUpdatePending = true;
        triggerAsyncUpdate();
    }
    catch (...)
    {
        CRASH_LOG_ERR ("Plugin list change", "exception caught");
    }
}

void MainContentComponent::handleAsyncUpdate()
{
    // Issue #33 D1: an editor close requested while a measurement/scan/
    // playback run was in flight is applied once the run finishes (the
    // sweep dereferences the plugin on the message thread, so destroying
    // it mid-run is a use-after-free). Re-triggers itself until the run
    // ends — covers success, failure and cancel paths alike.
    if (unloadPending)
    {
        if (! measurementSession->isRunning())
        {
            unloadPending = false;
            onPluginWindowClosed();
        }
        else
        {
            triggerAsyncUpdate();
        }
    }

    // Incremental list refresh (throttled via AsyncUpdater merge — see
    // changeListenerCallback; processed before the scan-complete block so
    // the list is fresh when a plugin-load selects a row).
    if (pluginListUpdatePending)
    {
        pluginListUpdatePending = false;
        try
        {
            pluginListBox->updateContent();
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Plugin list update", "exception caught");
        }
    }

    // Process scan result — always first so the list is refreshed before a
    // plugin-load tries to select the right row.
    if (scanUpdatePending.exchange (false))
    {
        try
        {
            if (scanDone)
            {
                statusLabel->setText (
                    juce::String (scannedCount.load()) + " plugins found",
                    juce::dontSendNotification);
            }
            else
            {
                statusLabel->setText ("Scan error", juce::dontSendNotification);
            }
            pluginListBox->updateContent();
            pluginListBox->repaint();
            scanButton->setEnabled (true);
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Scan UI update", "exception caught");
        }
    }

    // Process plugin-load result.
    if (loadUpdatePending.exchange (false))
    {
        // Issue #33 D1: a load that completed while a measurement/scan/
        // playback run is in flight must NOT be applied yet —
        // openEditorWindowFor destroys the current plugin, which the
        // sweep may still be processing. Re-queue instead: the update
        // loop re-runs once the run finishes (the re-trigger below keeps
        // an update pending for the job's whole duration).
        if (measurementSession->isRunning())
        {
            loadUpdatePending = true;
            triggerAsyncUpdate();
        }
        else
        {
            try
            {
                auto inst = std::move (pendingInstance);
                juce::String name = std::move (pendingName);
                openEditorWindowFor (std::move (inst), name);
            }
            catch (...)
            {
                CRASH_LOG_ERR ("Load UI update", "exception caught");
                loadingRunning = false;
            }
        }
    }

    // Process the parameter-scan result (before the measurement block —
    // the same ordering as the plugin-scan update above).
    if (paramScanUpdatePending.exchange (false))
    {
        try
        {
            scanInProgress = false;
            measurementInProgress = false;
            scanRunButton->setEnabled (true);
            stopScanButton->setEnabled (false);
            measureFreqButton->setEnabled (true);
            measureHarmonicButton->setEnabled (true);
            measureCompressionButton->setEnabled (true);
            measureGRButton->setEnabled (true);
            measureStereoButton->setEnabled (true);
            renderScanResult();
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Scan UI update", "exception caught");
            scanInProgress = false;
            measurementInProgress = false;
            scanRunButton->setEnabled (true);
            stopScanButton->setEnabled (false);
        }
    }

    // Render the measurement result on the right-panel plots.
    if (hasMeasurement)
    {
        hasMeasurement = false;

        // Measurement finished: re-arm the re-entry guard and re-enable
        // the measure buttons (empty-result path below also returns here).
        measurementInProgress = false;
        grLiveActive = false;
        measureFreqButton->setEnabled (true);
        measureHarmonicButton->setEnabled (true);
        measureCompressionButton->setEnabled (true);
        measureGRButton->setEnabled (true);
        measureStereoButton->setEnabled (true);

        // Non-signal sources are captured raw — show the capture summary
        // instead of analysis plots. Exception: the GR timeline analysis
        // (dynamic/file) renders its header plot.
        if (measurementResult.source == juce::String (Protocol::Source::signal))
        {
            switch (measurementResult.type)
            {
                case MeasurementSession::Type::frequencyResponse:
                    renderFrequencyResponse();
                    break;
                case MeasurementSession::Type::harmonicAnalysis:
                    renderHarmonicAnalysis();
                    break;
                case MeasurementSession::Type::compressionCurve:
                    renderCompressionCurve();
                    break;

                case MeasurementSession::Type::stereoWidth:
                    renderStereoWidth();
                    break;

                // Unreachable — the parser rejects gr_timeline for
                // Source::signal (defensive, keeps the switch exhaustive).
                case MeasurementSession::Type::grTimeline:
                    break;
            }
        }
        else if (measurementResult.type == MeasurementSession::Type::grTimeline)
        {
            renderGRTimeline (measurementResult.gr, buildGRStatusText (measurementResult.tau));
        }
        else
        {
            renderRawCapture();
        }
    }
}

bool MainContentComponent::getPluginDescription (int index, juce::PluginDescription& out)
{
    std::lock_guard<std::mutex> lock (listLock);
    auto& list = pluginManager->getKnownPlugins();
    auto types = list.getTypes();
    if (! juce::isPositiveAndBelow (index, types.size()))
        return false;
    out = types.getReference (index);
    return true;
}

void MainContentComponent::startMeasurement (const juce::String& type)
{
    if (! pluginLoaded)
    {
        statusLabel->setText ("Load a plugin first", juce::dontSendNotification);
        return;
    }

    // Re-entry guard: the measurement runs synchronously on the message
    // thread.  With the message loop yielding during the sweep (SweepRunner)
    // the button stays clickable, so ignore a second click while running.
    if (measurementInProgress)
        return;

    const auto sourceStr = selectedSourceString();

    // Source-specific prerequisites.
    if (sourceStr == juce::String (Protocol::Source::file)
        && ! selectedFile.existsAsFile())
    {
        statusLabel->setText ("Choose an audio file first", juce::dontSendNotification);
        return;
    }

    measurementInProgress = true;
    measureFreqButton->setEnabled (false);
    measureHarmonicButton->setEnabled (false);
    measureCompressionButton->setEnabled (false);
    measureGRButton->setEnabled (false);
    measureStereoButton->setEnabled (false);
    statusLabel->setText ("Measuring...", juce::dontSendNotification);

    // Issue #66 test seam: measurements process offline (a 5 s sweep
    // finishes in well under a second), so the "measuring" window above
    // is too short for automated UI tests to observe deterministically.
    // PLUGINLAB_GUI_MEASURE_DELAY_MS stretches exactly this window
    // (guard armed + buttons disabled) without reordering any state
    // transitions. Pumped, not slept: the message loop must keep
    // servicing UIA queries and re-entrant clicks (which the shared
    // guard rejects) — same contract as SweepRunner's yield-per-block.
    // Default unset/0 — zero impact on normal runs.
    if (const auto delayMs = juce::SystemStats::getEnvironmentVariable (
            "PLUGINLAB_GUI_MEASURE_DELAY_MS", "0").getIntValue(); delayMs > 0)
        juce::MessageManager::getInstance()->runDispatchLoopUntil (delayMs);

    // T4.4 live GR header: accumulate the streamed dry/wet blocks and
    // show the partial timeline while a GR measurement runs.
    grLiveActive = (type == juce::String (Protocol::MeasureType::grTimeline));
    if (grLiveActive)
    {
        liveDry = juce::AudioBuffer<float>();
        liveWet = juce::AudioBuffer<float>();
        lastGRUpdateMs = 0;
        grPlot->clear();
        grPlot->repaint();
    }

    // Build the measure command with the source field + source params.
    juce::String json = R"({"cmd":"measure","type":")" + type
                      + R"(","source":")" + sourceStr + R"(")";
    if (sourceStr == juce::String (Protocol::Source::file))
        json += R"(,"path":)" + juce::JSON::toString (selectedFile.getFullPathName());
    else if (sourceStr == juce::String (Protocol::Source::noise))
    {
        const double duration = noiseDurationBox->getText().getDoubleValue();
        if (duration > 0.0)
            json += R"(,"duration":)" + juce::String (duration);
    }
    json += "}";

    // Synchronous on the message thread (no IPC involved from the GUI).
    auto response = commandParser->handleCommand (json);

    // Surface errors (e.g. "measurement failed").  Success is reported by
    // handleAsyncUpdate once the result has been rendered to the plots.
    // On failure the completion callback never fires, so re-arm the
    // guard here (otherwise the measure buttons stay locked forever).
    // NOTE: JSON::parse returns a temporary var — the DynamicObject must
    // be read through a persistent local, otherwise obj dangles after the
    // full expression and getProperty() is a use-after-free (0xc0000005).
    const auto responseVar = juce::JSON::parse (response);
    if (auto* obj = responseVar.getDynamicObject())
    {
        if (! (bool) obj->getProperty (Protocol::Status::ok))
        {
            measurementInProgress = false;
            grLiveActive = false;
            measureFreqButton->setEnabled (true);
            measureHarmonicButton->setEnabled (true);
            measureCompressionButton->setEnabled (true);
            measureGRButton->setEnabled (true);
            measureStereoButton->setEnabled (true);
            statusLabel->setText ("Measure failed: "
                + obj->getProperty (Protocol::Status::error).toString(),
                juce::dontSendNotification);
        }
    }
}

juce::File MainContentComponent::defaultTimelinePath() const
{
    return juce::File::getCurrentWorkingDirectory().getChildFile ("pluginlab_timeline.json");
}

void MainContentComponent::setTimelineButtons()
{
    recordButton->setEnabled (pluginLoaded && ! timelineRecording);
    stopButton->setEnabled (timelineRecording);
    playButton->setEnabled (pluginLoaded && ! timelineRecording);
}

void MainContentComponent::startTimelineRecording()
{
    if (measurementInProgress || scanInProgress)
    {
        statusLabel->setText ("Busy - wait for the current job", juce::dontSendNotification);
        return;
    }
    if (! pluginLoaded)
    {
        statusLabel->setText ("Load a plugin first", juce::dontSendNotification);
        return;
    }

    const auto response = commandParser->handleCommand (R"({"cmd":"recordTimeline"})");
    const auto responseVar = juce::JSON::parse (response);
    if (auto* obj = responseVar.getDynamicObject())
    {
        if ((bool) obj->getProperty (Protocol::Status::ok))
        {
            timelineRecording = true;
            timelineProgressValue = -1.0;   // < 0 → indeterminate spinner
            statusLabel->setText ("Recording timeline - press Stop when done", juce::dontSendNotification);
        }
        else
        {
            statusLabel->setText ("Record failed: "
                + obj->getProperty (Protocol::Status::error).toString(), juce::dontSendNotification);
        }
    }
    setTimelineButtons();
}

void MainContentComponent::stopTimelineRecording()
{
    if (! timelineRecording)
    {
        statusLabel->setText ("Not recording", juce::dontSendNotification);
        return;
    }

    const auto json = juce::String (R"({"cmd":"stopTimeline","path":)")
                      + juce::JSON::toString (defaultTimelinePath().getFullPathName()) + "}";
    const auto response = commandParser->handleCommand (json);
    timelineRecording = false;
    timelineProgressValue = 0.0;
    setTimelineButtons();

    const auto responseVar = juce::JSON::parse (response);
    if (auto* obj = responseVar.getDynamicObject())
    {
        if ((bool) obj->getProperty (Protocol::Status::ok))
            statusLabel->setText ("Timeline exported: " + defaultTimelinePath().getFullPathName(),
                                  juce::dontSendNotification);
        else
            statusLabel->setText ("Stop failed: "
                + obj->getProperty (Protocol::Status::error).toString(), juce::dontSendNotification);
    }
}

void MainContentComponent::playTimeline()
{
    if (measurementInProgress || scanInProgress)
    {
        statusLabel->setText ("Busy - wait for the current job", juce::dontSendNotification);
        return;
    }
    if (! pluginLoaded)
    {
        statusLabel->setText ("Load a plugin first", juce::dontSendNotification);
        return;
    }

    const auto json = juce::String (R"({"cmd":"playTimeline","path":)")
                      + juce::JSON::toString (defaultTimelinePath().getFullPathName())
                      + R"(,"rate":1.0})";
    // Re-entry guard: this run blocks the message thread (~5 s) while the
    // message loop yields, so measure/scan/record clicks stay clickable.
    // measurementInProgress is the shared guard — set it for the run so a
    // re-entrant click no-ops instead of launching an overlapping run.
    measurementInProgress = true;
    timelineProgressValue = -1.0;   // spinner while the blocking run executes
    timelineProgress->setTextToDisplay ("Playing...");
    statusLabel->setText ("Playing timeline...", juce::dontSendNotification);

    const auto response = commandParser->handleCommand (json);

    measurementInProgress = false;
    timelineProgressValue = 1.0;
    timelineProgress->setTextToDisplay ({});
    setTimelineButtons();

    const auto responseVar = juce::JSON::parse (response);
    if (auto* obj = responseVar.getDynamicObject())
    {
        if ((bool) obj->getProperty (Protocol::Status::ok))
            statusLabel->setText ("Playback done: "
                + obj->getProperty ("wav_path").toString(), juce::dontSendNotification);
        else
            statusLabel->setText ("Play failed: "
                + obj->getProperty (Protocol::Status::error).toString(), juce::dontSendNotification);
    }
}

juce::String MainContentComponent::selectedSourceString() const
{
    switch (selectedSource())
    {
        case MeasurementSession::Source::file:    return juce::String (Protocol::Source::file);
        case MeasurementSession::Source::noise:   return juce::String (Protocol::Source::noise);
        case MeasurementSession::Source::dynamic: return juce::String (Protocol::Source::dynamic);
        default: return juce::String (Protocol::Source::signal);
    }
}

void MainContentComponent::updateSourceControls()
{
    const bool isFile  = selectedSource() == MeasurementSession::Source::file;
    const bool isNoise = selectedSource() == MeasurementSession::Source::noise;
    chooseFileButton->setVisible (isFile);
    noiseDurationLabel->setVisible (isNoise);
    noiseDurationBox->setVisible (isNoise);
}

void MainContentComponent::chooseAudioFile()
{
    // Kept alive as a member: the native dialog runs async on the message
    // thread and the chooser must outlive this call.
    fileChooser = std::make_unique<juce::FileChooser> (
        "Select audio file",
        juce::File::getCurrentWorkingDirectory(),
        "*.wav;*.aif;*.aiff;*.flac;*.mp3;*.ogg", true);
    fileChooser->launchAsync (juce::FileBrowserComponent::openMode
                              | juce::FileBrowserComponent::canSelectFiles,
        [this] (const juce::FileChooser& fc)
        {
            auto f = fc.getResult();
            if (f.existsAsFile())
            {
                selectedFile = f;
                statusLabel->setText ("File: " + f.getFileName(),
                                      juce::dontSendNotification);
            }
        });
}

void MainContentComponent::openEditorWindowFor (std::unique_ptr<juce::AudioPluginInstance> instance,
                           const juce::String& name)
{
    // Issue #33 D2: null the parser/session pointers BEFORE destroying
    // the previous instance (a worker command can then never dereference
    // it mid-destruction — see detachCurrentPlugin).
    detachCurrentPlugin();
    pluginLoaded = false;
    livePlugin = nullptr;

    if (!instance)
    {
        CRASH_LOG_WARN ("Load failed", name);
        statusLabel->setText ("Failed: " + name, juce::dontSendNotification);
        loadingRunning = false;
        // Issue #66: a failed reload must re-disable the timeline buttons
        // (they were enabled by the previously loaded plugin).
        setTimelineButtons();
        return;
    }

    auto* editor = PluginManager::createEditorSafe (instance.get());

    // Fall back to the generic parameter editor when the plugin has no
    // native GUI (createEditor returned null). The plugin is still fully
    // usable: the generic editor shows all its parameters as sliders.
    if (editor == nullptr)
    {
        try
        {
            editor = new juce::GenericAudioProcessorEditor (*instance);
        }
        catch (...)
        {
            CRASH_LOG_ERR ("Generic editor crash", name);
            editor = nullptr;
        }
    }

    if (editor)
    {
        // Place the editor window next to the main window (right of it,
        // or below when the screen is too narrow) so it never covers the
        // right panel where the measurement plots live.
        editorWindow = std::make_unique<PluginEditorWindow> (
            std::move (instance), editor, name,
            [this] { onPluginWindowClosed(); },
            getScreenBounds());

        // Wire the loaded plugin into the IPC pipeline
        auto* rawInstance = editorWindow->getPluginInstance();
        commandParser->setPluginInstance (rawInstance);
        measurementSession->setPluginInstance (rawInstance);
        livePlugin = rawInstance;
        pluginLoaded = true;

        // Issue #66: a successful load must enable Record/Play (they
        // started disabled; setTimelineButtons reads pluginLoaded).
        setTimelineButtons();

        // Populate the scan parameter combo from the loaded plugin.
        fillScanParamCombo (rawInstance);

        const bool isGeneric = dynamic_cast<juce::GenericAudioProcessorEditor*> (editor) != nullptr;
        CRASH_LOG_INFO (isGeneric ? "Editor ok (generic)" : "Editor ok", name + " "
            + juce::String (editorWindow->getWidth()) + "x"
            + juce::String (editorWindow->getHeight()));
        statusLabel->setText ("Loaded: " + name, juce::dontSendNotification);
    }
    else
    {
        CRASH_LOG_WARN ("No editor", name);
        statusLabel->setText ("Loaded (no editor): " + name, juce::dontSendNotification);
    }

    loadingRunning = false;
}

void MainContentComponent::detachCurrentPlugin()
{
    if (commandParser)
        commandParser->setPluginInstance (nullptr);
    if (measurementSession)
        measurementSession->setPluginInstance (nullptr);
    unloadCurrentPlugin();
}

void MainContentComponent::onPluginWindowClosed()
{
    // Issue #33 D1: destroying the plugin while a measurement/scan/
    // playback run is in flight is a use-after-free — the sweep
    // dereferences the instance on the message thread. Defer the unload
    // to the job's end: the window hides immediately so the close feels
    // responsive, and the deferred unload is applied by handleAsyncUpdate
    // (self-re-triggering until the run finishes — covers success,
    // failure and cancel paths alike).
    if (measurementSession != nullptr && measurementSession->isRunning())
    {
        unloadPending = true;
        if (editorWindow != nullptr)
            editorWindow->setVisible (false);
        statusLabel->setText ("Closing after measurement finishes...",
                              juce::dontSendNotification);
        CRASH_LOG_INFO ("Editor close deferred", "measurement in progress");
        triggerAsyncUpdate();
        return;
    }

    detachCurrentPlugin();
    pluginLoaded = false;
    livePlugin = nullptr;

    // Issue #66: unloading must re-disable Record/Play.
    setTimelineButtons();

    // The scan parameter combo needs a plugin — empty + disable it.
    scanParamCombo->clear();
    scanParamCombo->setEnabled (false);
    scanParamIds.clear();
    scanProgressLabel->setText ("", juce::dontSendNotification);
    statusLabel->setText ("Ready", juce::dontSendNotification);
    CRASH_LOG_INFO ("Editor window closed", {});
}


//==============================================================================
class PluginLabWindow : public juce::DocumentWindow
{
public:
    PluginLabWindow (const juce::String& name)
        : DocumentWindow (name,
                          juce::Desktop::getInstance().getDefaultLookAndFeel()
                              .findColour (juce::ResizableWindow::backgroundColourId),
                          DocumentWindow::allButtons)
    {
        setUsingNativeTitleBar (true);
        setContentOwned (new MainContentComponent(), true);
        setResizable (true, true);
        centreWithSize (1400, 850);
        setVisible (true);
    }

    void closeButtonPressed() override
    {
        juce::JUCEApplication::getInstance()->systemRequestedQuit();
    }
};

//==============================================================================
class PluginLabApplication : public juce::JUCEApplication
{
public:
    PluginLabApplication() {}

    const juce::String getApplicationName() override       { return "Plugin Lab"; }
    const juce::String getApplicationVersion() override    { return "1.0.0"; }

    void initialise (const juce::String&) override
    {
        mainWindow = std::make_unique<PluginLabWindow> (getApplicationName());
    }

    void shutdown() override
    {
        mainWindow = nullptr;
    }

private:
    std::unique_ptr<PluginLabWindow> mainWindow;
};

START_JUCE_APPLICATION (PluginLabApplication)
