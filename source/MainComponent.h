#pragma once

#include <JuceHeader.h>
#include "host/PluginManager.h"
#include "host/ChildProcessCoordinator.h"
#include "host/ChildMeasureOrchestrator.h"
#include "ui/PluginEditorWindow.h"
#include "ui/PlotWidget.h"
#include "utils/CrashLog.h"
#include "ipc/PipeServer.h"
#include "ipc/CommandParser.h"
#include "ipc/Protocol.h"
#include "capture/MeasurementSession.h"
#include "analysis/FreqResponse.h"
#include "analysis/GainReduction.h"
#include "scan/ScanEngine.h"
#include <atomic>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

//==============================================================================
// MainContentComponent class declaration, split out of Main.cpp (issue #114):
// a declaration header plus implementation TUs. The bodies of the two heaviest
// responsibility groups live in MainComponentRenderers.cpp (measurement
// rendering) and MainComponentScanLoad.cpp (scan/load thread lifecycle);
// everything else stays in Main.cpp. Every moved body is verbatim apart from
// the out-of-line qualification — member access, thread identity invariants
// (docs/adr/0004) and destruction order are unchanged.
//==============================================================================
class MainContentComponent : public juce::Component,
                             private juce::ListBoxModel,
                             private juce::AsyncUpdater,
                             private juce::ChangeListener,
                             private juce::Timer
{
public:
    MainContentComponent();
    ~MainContentComponent() override;
    void resized() override;
    //==============================================================================
    int getNumRows() override;
    void paintListBoxItem (int row, juce::Graphics& g,
                           int width, int height, bool selected) override;
    void selectedRowsChanged (int row) override;
    //==============================================================================
    /** KnownPluginList : ChangeBroadcaster callback (plan step 2 — incremental UI).
     *  Runs on the message thread (ChangeBroadcaster posts via its internal
     *  AsyncUpdater, auto-merged ≤50ms), so every newly discovered plugin refreshes
     *  the list immediately instead of waiting for the whole scan to finish. */
    void changeListenerCallback (juce::ChangeBroadcaster*) override;
    //==============================================================================
    /** Called on the message thread when a background job has finished and
     *  called triggerAsyncUpdate().  Processes whichever update is pending:
     *  scan completion or plugin-load completion.
     */
    void handleAsyncUpdate() override;
private:
    //==============================================================================
    // Background-thread completion channels (plan step 0). Each dedicated worker
    // writes ONLY into these shared_ptr-owned structs (never into members of
    // MainContentComponent directly), so an abandoned thread's late completion
    // is safe: the message-thread notify lambda checks the alive flag (serialized
    // with the destructor) before copying results into this->*.

    struct ScanOutcome
    {
        std::atomic<bool> done { false };   // true = scan completed, false = crash
        std::atomic<bool> ready { false };  // worker finished; join() is then safe
    };

    struct LoadOutcome
    {
        std::unique_ptr<juce::AudioPluginInstance> instance;
        juce::String name;
        std::atomic<bool> ready { false };
    };

    //==============================================================================
    std::atomic<bool> scanDone { false };
    std::atomic<bool> scanRunning { false };
    std::atomic<bool> loadingRunning { false };
    std::atomic<int> scanGeneration { 0 };   // stale-completion guard for scans
    std::atomic<int> loadGeneration { 0 };   // stale-completion guard for loads
    std::mutex listLock;

    // IPC between background threads (write) and handleAsyncUpdate (read).
    // Only one job per category runs at a time (scanRunning / loadingRunning
    // gates), so a single slot per category is safe.
    std::atomic<bool> scanUpdatePending { false };
    std::atomic<bool> loadUpdatePending { false };
    bool pluginListUpdatePending = false;   // 消息线程专用（增量列表刷新，AsyncUpdater 合并节流）
    std::atomic<int>  scannedCount { 0 };
    std::unique_ptr<juce::AudioPluginInstance> pendingInstance;
    juce::String pendingName;

    // Returns a COPY of the plugin description for the given row, guarded by
    // listLock. Returning a copy (not a pointer into the list) is essential:
    // the scan thread may re-enter the list after the lock is released, which
    // would leave a returned raw pointer dangling (use-after-free).
    bool getPluginDescription (int index, juce::PluginDescription& out);
    //==============================================================================
    // Measurement rendering — one renderer per measurement type. Each clears
    // both plots and sets the axis labels before drawing, so switching between
    // measurement types never mixes stale data or mismatched axes.

    /** Frequency response: magnitude (top) + phase (bottom), log-X. */
    void renderFrequencyResponse() const;
    /** Harmonic analysis: magnitudes of the first tone (order 1..N), THD in
     *  the status label. Linear-X, bottom plot stays empty. */
    void renderHarmonicAnalysis() const;
    /** Compression curve: input vs output level; fitted parameters in the
     *  status label. Linear-X, bottom plot stays empty. */
    void renderCompressionCurve() const;
    /** stereo_width (issue #104): width_db(f) and correlation(f) on the header
     *  plot (log X). The mid/side magnitude responses share the same data but
     *  are two more curves on a different dB scale, so they are not drawn here;
     *  the exported JSON carries all four arrays. */
    void renderStereoWidth() const;
    //==============================================================================
    /** 扫描看门狗（计划步骤 4）：消息线程 Timer 轮询 PluginManager 的扫描进度。
     *  若 progress 在 kScanHangTimeoutMs 内无任何变化 → 判定某个插件 DLL 挂起
     *  （scanNextFile 永不返回，无法进程内终止）→ 黑名单当前文件（立即持久化，
     *  重启不重挂）+ abandon 卡死线程 + 复位 scanRunning（UI 可操作）+ 挂起计数。
     *  挂起达到 kMaxScanHangs 后停止自动重扫（每次挂起泄漏一线程+锁一 DLL）。
     *  扫描正常完成时 notify 会 stopTimer()。 */
    void timerCallback() override;
    //==============================================================================
    void scanPlugins();
    //==============================================================================
    void loadPluginByDescription (const juce::PluginDescription& desc);
    //==============================================================================
    void loadPlugin (int index);
    void unloadCurrentPlugin();
    //==============================================================================
    /** Start a measurement from the GUI.  Runs on the message thread.
     *
     *  All three measurement types are wired end-to-end: handleCommand
     *  executes synchronously here (the GUI freezes while measuring — a known
     *  Pro-Q 4 thread-affinity requirement), and the result is pushed to the
     *  plots via measurementCompleteCallback → handleAsyncUpdate.
     */
    void startMeasurement (const juce::String& type);
    //==============================================================================
    // Timeline record/playback (B3) — GUI mirror of the IPC timeline commands
    // (recordTimeline/stopTimeline/playTimeline).

    /** Default timeline export/playback file in the app's working directory. */
    juce::File defaultTimelinePath() const;
    /** Keep the three timeline buttons consistent with the plugin/recording state. */
    void setTimelineButtons();
    /** GUI Record: start non-blocking parameter-automation recording. */
    void startTimelineRecording();
    /** GUI Stop: detach the recorder and export the timeline JSON. */
    void stopTimelineRecording();
    /** GUI Play: replay the timeline through a measurement run (blocking on
     *  the message thread; SweepRunner yields the loop, so the progress bar's
     *  own timer keeps repainting during the ~5 s run). */
    void playTimeline();
    //==============================================================================
    // Parameter-scan helpers (T3.3).

    /** Fill the scan parameter combo from the loaded plugin (name shown,
     *  stable ID stored in scanParamIds). */
    void fillScanParamCombo (juce::AudioPluginInstance* inst);
    /** Start a parameter scan from the GUI. Runs synchronously on the
     *  message thread (mirroring startMeasurement); the result arrives via
     *  scanCompleteCallback → handleAsyncUpdate. */
    void startScan();
    /** Parse a comma-separated list of normalized values (0..1). Returns
     *  false when no values are present or any value is out of range. */
    bool parseScanValues (const juce::String& text, std::vector<float>& out) const;
    /** Recompute the "≈ N s" scan-duration estimate (values × per-round). */
    void updateScanEstimate();
    /** Rough seconds per scan round for the current source/type. */
    double estimateSecondsPerRound() const;
    /** Render the completed scan: for a frequency-response scan, one curve
     *  per family entry on each plot, coloured with the HSL palette. Other
     *  scan types are reported in the status bar (curve rendering is
     *  freq-first; harmonic/compression curves are phase 4+). */
    void renderScanResult();
    //==============================================================================
    // Input-source helpers.

    MeasurementSession::Source selectedSource() const
    {
        switch (sourceCombo->getSelectedId())
        {
            case 2: return MeasurementSession::Source::file;
            case 3: return MeasurementSession::Source::noise;
            case 4: return MeasurementSession::Source::dynamic;
            default: return MeasurementSession::Source::signal;
        }
    }

    juce::String selectedSourceString() const;
    void updateSourceControls();
    /** Drop the previous measurement result when the source changes, so the
     *  plots never mix stale results from a different input source. Also
     *  clears any scan result. */
    void clearMeasurementDisplay();
    void chooseAudioFile();
    /** Raw capture (non-signal, non-GR source): clear both plots and show the
     *  capture summary in the status bar (GR timeline is analyzed instead). */
    void renderRawCapture() const;
    //==============================================================================
    // GR timeline (T4.4) — live header plot + completion rendering.

    /** Append one block to a live accumulation buffer (grows to fit). */
    static void appendLiveBlock (juce::AudioBuffer<float>& dst,
                                 const juce::AudioBuffer<float>& src)
    {
        if (src.getNumSamples() <= 0)
            return;

        const int oldSamples = dst.getNumSamples();
        const int newSamples = oldSamples + src.getNumSamples();
        const int numChans = juce::jmax (dst.getNumChannels(), src.getNumChannels());

        dst.setSize (numChans, newSamples, true, false, true);
        for (int ch = 0; ch < src.getNumChannels(); ++ch)
            dst.copyFrom (ch, oldSamples, src, ch, 0, src.getNumSamples());
    }

    /** Recompute the partial GR timeline from the accumulated dry/wet blocks
     *  and refresh the header plot (message thread, throttled to 50 ms). */
    void updateLiveGR();
    /** Render a GR timeline (live partial or final) on the header plot. The
     *  status label is only touched when statusMsg is non-empty. */
    void renderGRTimeline (const GainReduction::Result& gr,
                           const juce::String& statusMsg) const;
    /** Status text for a completed GR measurement (tau summary when valid). */
    static juce::String buildGRStatusText (const TimeConstants::Result& tau)
    {
        juce::String msg = "GR timeline complete";
        if (tau.valid)
            msg += ": attack " + juce::String (tau.tauAttackSec * 1000.0, 2) + " ms, release "
                   + juce::String (tau.tauReleaseSec * 1000.0, 2) + " ms";
        else
            msg += ", tau not estimable (no controlled edges)";
        return msg;
    }

    /** Show the GR header plot while the GR timeline type is selected
     *  (regardless of source — the file source also produces GR timelines). */
    void updateGRPlotVisibility();
    //==============================================================================
    void openEditorWindowFor (std::unique_ptr<juce::AudioPluginInstance> instance,
                               const juce::String& name);
    //==============================================================================
    /** Detach the plugin from the IPC pipeline BEFORE destroying it (issue
     *  #33 D2). The pointer swap is lock-guarded inside CommandParser, so
     *  the null swap must complete before the instance dies: a worker
     *  command that grabbed the lock after the swap sees nullptr (→ "no
     *  plugin loaded") instead of a pointer that is about to be destroyed;
     *  one that grabbed it earlier finishes its dereference before the swap
     *  can proceed. Must run on the message thread. */
    void detachCurrentPlugin();
    void onPluginWindowClosed();
    //==============================================================================
    // Member destruction order = REVERSE declaration order:
    //   the UI members below are destroyed first, then pluginManager (declared
    //   above the UI block), then the IPC members (declared first, destroyed
    //   last), then the atomics / mutex.
    // The explicit cleanup in ~MainContentComponent (cancel→shutdown→abandon
    // threads) runs BEFORE natural destruction, so IPC members are guaranteed
    // alive during shutdown. Abandoned scan/load workers hold their own
    // shared_ptr to PluginManager, so it stays alive until they finish and no
    // worker ever touches a destroyed member (its completion lambda is
    // alive-guarded on the message thread).

    // --- IPC pipeline (declared before pool/mgr for reverse-destruction order) ---
    std::unique_ptr<MeasurementSession> measurementSession;
    std::unique_ptr<CommandParser> commandParser;
    std::unique_ptr<PipeServer> pipeServer;

    // Block D (out-of-process measurement): the coordinator owns the child
    // lifecycle, the orchestrator the D3 crash-recovery sequence. Declared
    // with the IPC block so the coordinator's reader thread is stopped in
    // ~MainContentComponent (step 3.5) before any of these die; the onCrash
    // closure additionally holds its own shared_ptr copy of PluginManager and
    // the GUI hop is alive-guarded via childAlive. childPluginPath is written
    // on the message thread (loadPluginByDescription) and read on the reader
    // thread (onCrash) — guarded by childPluginPathLock.
    std::unique_ptr<PluginHostChildCoordinator> childCoordinator;
    std::unique_ptr<ChildMeasureOrchestrator> childMeasureOrchestrator;
    std::shared_ptr<std::atomic<bool>> childAlive;
    std::mutex childPluginPathLock;
    juce::String childPluginPath;

    // Measurement result held for UI rendering (T6/T8: all three types)
    MeasurementResults measurementResult;
    bool hasMeasurement = false;

    // --- Core ---
    // Shared: an abandoned scan/load worker keeps the manager alive until the
    // hung DLL call returns (plan step 0; see the destructor comments).
    std::shared_ptr<PluginManager> pluginManager;

    // Dedicated one-shot worker threads (plan step 0) — the ThreadPool no longer
    // carries scan/load jobs. The destructor abandons a hung worker via
    // release() instead of joining (bounded by the step-4 watchdog hang cap);
    // the alive flags are checked on the message thread, serialized with the
    // destructor, so abandoned workers can never touch destroyed members.
    std::unique_ptr<std::thread> scanThread;
    std::unique_ptr<std::thread> loadThread;
    std::shared_ptr<std::atomic<bool>> scanAlive;
    std::shared_ptr<std::atomic<bool>> loadAlive;
    std::shared_ptr<ScanOutcome> scanOutcome;
    std::shared_ptr<LoadOutcome> loadOutcome;

    std::unique_ptr<juce::ListBox> pluginListBox;
    std::unique_ptr<juce::Label> statusLabel;
    std::unique_ptr<juce::TextButton> scanButton;
    std::unique_ptr<juce::TextButton> clearBlacklistButton;   // 计划步骤 4：清除黑名单重扫

    // Measurement control row (right panel, above the plots)
    std::unique_ptr<juce::TextButton> measureFreqButton;
    std::unique_ptr<juce::TextButton> measureHarmonicButton;
    std::unique_ptr<juce::TextButton> measureCompressionButton;
    std::unique_ptr<juce::TextButton> measureGRButton;
    std::unique_ptr<juce::TextButton> measureStereoButton;   // stereo_width (issue #104)

    // Input source selector + source-specific controls
    std::unique_ptr<juce::ComboBox> sourceCombo;
    std::unique_ptr<juce::TextButton> chooseFileButton;
    std::unique_ptr<juce::Label> noiseDurationLabel;
    std::unique_ptr<juce::TextEditor> noiseDurationBox;
    std::unique_ptr<juce::FileChooser> fileChooser;  // kept alive during async launch
    juce::File selectedFile;
    bool pluginLoaded = false;

    // Parameter-scan panel (right panel, row 3)
    std::unique_ptr<juce::ComboBox> scanParamCombo;
    std::unique_ptr<juce::TextEditor> scanValuesBox;
    std::unique_ptr<juce::Label> scanEstimateLabel;
    std::unique_ptr<juce::TextButton> scanRunButton;
    std::unique_ptr<juce::TextButton> stopScanButton;
    std::unique_ptr<juce::Label> scanProgressLabel;

    // Timeline record/playback panel (B3) — GUI mirror of the IPC timeline
    // commands (recordTimeline/stopTimeline/playTimeline).
    std::unique_ptr<juce::TextButton> recordButton;
    std::unique_ptr<juce::TextButton> stopButton;
    std::unique_ptr<juce::TextButton> playButton;
    double timelineProgressValue = 0.0;   // referenced by the ProgressBar below
    std::unique_ptr<juce::ProgressBar> timelineProgress;
    uint32 lastTimelineProgressMs = 0;    // issue #2: ~50 ms throttle for the progress display
    bool timelineRecording = false;

    /** Stable parameter IDs parallel to scanParamCombo items (item i+1 → ids[i]). */
    std::vector<juce::String> scanParamIds;

    /** Measurement type used by the scan — follows the last clicked measure
     *  button (default: frequency response). */
    juce::String currentMeasureType = juce::String (Protocol::MeasureType::freq);

    // Scan result held for UI rendering
    ScanEngine::ScanResult lastScanResult;
    juce::String lastScanType;

    // Re-entry guard for the synchronous GUI scan (mirrors measurementInProgress).
    bool scanInProgress = false;
    std::atomic<bool> paramScanUpdatePending { false };

    // Re-entry guard: a measurement runs synchronously on the message thread
    // (~5 s), so a second click must be ignored while one is in progress.
    bool measurementInProgress = false;

    // Issue #33 D1: an editor-close (or completed load) deferred while a
    // measurement/scan/playback run was in flight — applied by
    // handleAsyncUpdate once the run finishes. Message thread only.
    bool unloadPending = false;

    // Right-panel frequency-response plots
    std::unique_ptr<PlotWidget> magPlot;
    std::unique_ptr<PlotWidget> phasePlot;

    // GR header (T4.4): GR_dB(t) timeline, live while measuring.
    std::unique_ptr<PlotWidget> grPlot;
    std::unique_ptr<PlotWidget> stereoPlot;   // stereo_width header (issue #104)
    bool grLiveActive = false;
    juce::AudioBuffer<float> liveDry;          // accumulated dry blocks
    juce::AudioBuffer<float> liveWet;          // accumulated wet blocks
    uint32_t lastGRUpdateMs = 0;               // throttling (50 ms)
    juce::AudioPluginInstance* livePlugin = nullptr;  // latency source

    std::unique_ptr<PluginEditorWindow> editorWindow;

    JUCE_DECLARE_NON_COPYABLE_WITH_LEAK_DETECTOR (MainContentComponent)
};
