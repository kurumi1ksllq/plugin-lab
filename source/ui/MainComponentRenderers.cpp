#include "../MainComponent.h"

//==============================================================================
// Measurement rendering, split out of Main.cpp (issue #114). Each function is
// a MainContentComponent member defined out-of-line; the class declaration
// lives in MainComponent.h. Bodies are verbatim moves (same statements, same
// order, same UI side effects).
//==============================================================================

void MainContentComponent::renderFrequencyResponse() const
{
    magPlot->setAxisLabels ("Frequency (Hz)", "Magnitude (dB)");
    magPlot->setXAxisLog (true);
    phasePlot->setAxisLabels ("Frequency (Hz)", "Phase (degrees)");
    phasePlot->setXAxisLog (true);

    auto& raw = measurementResult.freq.raw;

    // Empty-result guard: leave the plots untouched.
    if (raw.empty())
    {
        statusLabel->setText ("Measurement complete (no data)",
                              juce::dontSendNotification);
        return;
    }

    statusLabel->setText ("Measurement complete: "
        + juce::String (static_cast<int> (raw.size()))
        + " frequency points", juce::dontSendNotification);

    // Magnitude curve (cyan).
    PlotWidget::Series magSeries;
    magSeries.name = "Magnitude";
    magSeries.colour = juce::Colours::cyan;
    magSeries.lineWidth = 2.0f;
    magSeries.x.reserve (raw.size());
    magSeries.y.reserve (raw.size());
    for (const auto& p : raw)
    {
        magSeries.x.push_back (static_cast<float> (p.frequency));
        magSeries.y.push_back (static_cast<float> (p.magnitudeDB));
    }

    magPlot->clear();
    magPlot->addSeries (std::move (magSeries));
    magPlot->repaint();

    // Phase curve (yellow).
    PlotWidget::Series phaseSeries;
    phaseSeries.name = "Phase";
    phaseSeries.colour = juce::Colours::yellow;
    phaseSeries.lineWidth = 2.0f;
    phaseSeries.x.reserve (raw.size());
    phaseSeries.y.reserve (raw.size());
    for (const auto& p : raw)
    {
        phaseSeries.x.push_back (static_cast<float> (p.frequency));
        phaseSeries.y.push_back (static_cast<float> (p.phaseDeg));
    }

    phasePlot->clear();
    phasePlot->addSeries (std::move (phaseSeries));
    phasePlot->repaint();
}

void MainContentComponent::renderHarmonicAnalysis() const
{
    magPlot->setAxisLabels ("Harmonic Order", "Magnitude (dB)");
    magPlot->setXAxisLog (false);
    phasePlot->setAxisLabels ("Harmonic Order", "Magnitude (dB)");
    phasePlot->setXAxisLog (false);
    phasePlot->clear();
    phasePlot->repaint();

    auto& tones = measurementResult.harmonic.tones;

    // Empty-result guard: leave the plots untouched.
    if (tones.empty())
    {
        statusLabel->setText ("Measurement complete (no data)",
                              juce::dontSendNotification);
        return;
    }

    // Render the first tone's spectrum: fundamental as order 1, then each
    // measured harmonic.
    const auto& tone = tones[0];

    PlotWidget::Series harmSeries;
    harmSeries.name = "Harmonics";
    harmSeries.colour = juce::Colours::cyan;
    harmSeries.lineWidth = 2.0f;
    harmSeries.x.push_back (1.0f);
    harmSeries.y.push_back (static_cast<float> (tone.fundamentalDB));
    for (const auto& h : tone.harmonics)
    {
        harmSeries.x.push_back (static_cast<float> (h.order));
        harmSeries.y.push_back (static_cast<float> (h.magnitudeDB));
    }

    magPlot->clear();
    magPlot->addSeries (std::move (harmSeries));
    magPlot->repaint();

    statusLabel->setText ("THD: " + juce::String (tone.thdPercent, 2)
        + "% @ " + juce::String (tone.fundamentalFreq, 0)
        + " Hz", juce::dontSendNotification);
}

void MainContentComponent::renderCompressionCurve() const
{
    magPlot->setAxisLabels ("Input (dB)", "Output (dB)");
    magPlot->setXAxisLog (false);
    phasePlot->setAxisLabels ("Input (dB)", "Gain Reduction (dB)");
    phasePlot->setXAxisLog (false);
    phasePlot->clear();
    phasePlot->repaint();

    auto& curve = measurementResult.compression.curve;

    // Empty-result guard: leave the plots untouched.
    if (curve.empty())
    {
        statusLabel->setText ("Measurement complete (no data)",
                              juce::dontSendNotification);
        return;
    }

    PlotWidget::Series curveSeries;
    curveSeries.name = "Compression";
    curveSeries.colour = juce::Colours::cyan;
    curveSeries.lineWidth = 2.0f;
    curveSeries.x.reserve (curve.size());
    curveSeries.y.reserve (curve.size());
    for (const auto& p : curve)
    {
        curveSeries.x.push_back (static_cast<float> (p.inputDB));
        curveSeries.y.push_back (static_cast<float> (p.outputDB));
    }

    magPlot->clear();
    magPlot->addSeries (std::move (curveSeries));
    magPlot->repaint();

    const auto& f = measurementResult.compression.fitted;
    statusLabel->setText ("Ratio " + juce::String (f.ratio, 2) + ":1, threshold "
        + juce::String (f.thresholdDB, 1) + " dB, knee "
        + juce::String (f.kneeDB, 1) + " dB", juce::dontSendNotification);
}

void MainContentComponent::renderStereoWidth() const
{
    stereoPlot->setAxisLabels ("Frequency (Hz)", "Width (dB) / Correlation");
    stereoPlot->setXAxisLog (true);
    stereoPlot->setAutoFitY (true);
    stereoPlot->clear();

    const auto& stereo = measurementResult.stereo;

    if (stereo.widthDB.empty() && stereo.correlation.empty())
    {
        statusLabel->setText ("Measurement complete (no data)",
                              juce::dontSendNotification);
        stereoPlot->repaint();
        return;
    }

    PlotWidget::Series widthSeries;
    widthSeries.name = "Width";
    widthSeries.colour = juce::Colours::cyan;
    widthSeries.lineWidth = 2.0f;
    widthSeries.x.reserve (stereo.widthDB.size());
    widthSeries.y.reserve (stereo.widthDB.size());
    for (const auto& p : stereo.widthDB)
    {
        widthSeries.x.push_back (static_cast<float> (p.frequency));
        widthSeries.y.push_back (static_cast<float> (p.widthDB));
    }
    stereoPlot->addSeries (std::move (widthSeries));

    PlotWidget::Series corrSeries;
    corrSeries.name = "Correlation";
    corrSeries.colour = juce::Colours::orange;
    corrSeries.lineWidth = 1.5f;
    corrSeries.x.reserve (stereo.correlation.size());
    corrSeries.y.reserve (stereo.correlation.size());
    for (const auto& p : stereo.correlation)
    {
        corrSeries.x.push_back (static_cast<float> (p.frequency));
        corrSeries.y.push_back (static_cast<float> (p.rho));
    }
    stereoPlot->addSeries (std::move (corrSeries));

    stereoPlot->repaint();

    // Mean correlation is the one-number summary a user can act on:
    // 1.0 = untouched/mono, lower = the plugin widened the field.
    double meanRho = 0.0;
    for (const auto& p : stereo.correlation)
        meanRho += p.rho;
    if (! stereo.correlation.empty())
        meanRho /= static_cast<double> (stereo.correlation.size());

    statusLabel->setText ("Stereo width: " + juce::String (static_cast<int> (stereo.widthDB.size()))
                          + " points, mean correlation " + juce::String (meanRho, 3),
                          juce::dontSendNotification);
}

void MainContentComponent::renderScanResult()
{
    const bool isFreq = (lastScanType == juce::String (Protocol::MeasureType::freq));

    if (! isFreq || lastScanResult.family.empty())
    {
        magPlot->clear();
        magPlot->repaint();
        phasePlot->clear();
        phasePlot->repaint();
        statusLabel->setText ("Scan complete: "
            + juce::String (static_cast<int> (lastScanResult.family.size()))
            + " runs" + (isFreq ? "" : " (curves only for frequency response)"),
            juce::dontSendNotification);
        return;
    }

    magPlot->setAxisLabels ("Frequency (Hz)", "Magnitude (dB)");
    magPlot->setXAxisLog (true);
    phasePlot->setAxisLabels ("Frequency (Hz)", "Phase (degrees)");
    phasePlot->setXAxisLog (true);
    magPlot->clear();
    phasePlot->clear();

    const int numCurves = static_cast<int> (lastScanResult.family.size());
    auto palette = PlotWidget::getPalette (numCurves);

    int drawn = 0;
    for (int i = 0; i < numCurves; ++i)
    {
        const auto& entry = lastScanResult.family[static_cast<size_t> (i)];
        if (entry.freq.raw.empty())
            continue;

        const juce::String curveName = entry.paramValueText.isNotEmpty()
                                           ? entry.paramValueText
                                           : juce::String (entry.paramValue, 3);

        PlotWidget::Series magSeries;
        magSeries.name = curveName;
        magSeries.colour = palette[static_cast<size_t> (i)];
        magSeries.lineWidth = 2.0f;
        magSeries.x.reserve (entry.freq.raw.size());
        magSeries.y.reserve (entry.freq.raw.size());
        for (const auto& p : entry.freq.raw)
        {
            magSeries.x.push_back (static_cast<float> (p.frequency));
            magSeries.y.push_back (static_cast<float> (p.magnitudeDB));
        }
        magPlot->addSeries (std::move (magSeries));

        PlotWidget::Series phaseSeries;
        phaseSeries.name = curveName;
        phaseSeries.colour = palette[static_cast<size_t> (i)];
        phaseSeries.lineWidth = 2.0f;
        phaseSeries.x.reserve (entry.freq.raw.size());
        phaseSeries.y.reserve (entry.freq.raw.size());
        for (const auto& p : entry.freq.raw)
        {
            phaseSeries.x.push_back (static_cast<float> (p.frequency));
            phaseSeries.y.push_back (static_cast<float> (p.phaseDeg));
        }
        phasePlot->addSeries (std::move (phaseSeries));

        ++drawn;
    }

    magPlot->repaint();
    phasePlot->repaint();

    statusLabel->setText ("Scan complete: " + juce::String (drawn)
        + " curves, " + juce::String (numCurves) + " runs",
        juce::dontSendNotification);
}

void MainContentComponent::clearMeasurementDisplay()
{
    hasMeasurement = false;
    measurementResult = MeasurementResults{};
    lastScanResult = ScanEngine::ScanResult{};
    scanProgressLabel->setText ("", juce::dontSendNotification);
    magPlot->clear();
    magPlot->repaint();
    phasePlot->clear();
    phasePlot->repaint();
    grPlot->clear();
    grPlot->repaint();
}

void MainContentComponent::renderRawCapture() const
{
    magPlot->clear();
    magPlot->repaint();
    phasePlot->clear();
    phasePlot->repaint();

    statusLabel->setText ("Raw capture: " + juce::String (measurementResult.rawSamples)
        + " samples @ " + juce::String (measurementResult.rawSampleRate, 0) + " Hz",
        juce::dontSendNotification);
}

void MainContentComponent::updateLiveGR()
{
    if (liveDry.getNumSamples() == 0 || liveWet.getNumSamples() == 0)
        return;

    const double sr = measurementSession->getSampleRate();
    const int latency = (livePlugin != nullptr) ? livePlugin->getLatencySamples() : 0;
    renderGRTimeline (GainReduction::analyze (liveDry, liveWet, sr, latency), {});
}

void MainContentComponent::renderGRTimeline (const GainReduction::Result& gr,
                       const juce::String& statusMsg) const
{
    grPlot->setAxisLabels ("Time (s)", "Gain Reduction (dB)");
    grPlot->setXAxisLog (false);
    grPlot->setAutoFitY (true);
    grPlot->clear();

    if (! gr.timeline.empty())
    {
        PlotWidget::Series series;
        series.name = "GR";
        series.colour = juce::Colours::cyan;
        series.lineWidth = 2.0f;
        series.x.reserve (gr.timeline.size());
        series.y.reserve (gr.timeline.size());
        for (const auto& p : gr.timeline)
        {
            series.x.push_back (static_cast<float> (p.timeSec));
            series.y.push_back (static_cast<float> (p.grDB));
        }
        grPlot->addSeries (std::move (series));
    }

    grPlot->repaint();

    if (statusMsg.isNotEmpty())
        statusLabel->setText (statusMsg, juce::dontSendNotification);
}

void MainContentComponent::updateGRPlotVisibility()
{
    const bool showGR = (currentMeasureType
                         == juce::String (Protocol::MeasureType::grTimeline));
    const bool showStereo = (currentMeasureType
                             == juce::String (Protocol::MeasureType::stereoWidth));
    grPlot->setVisible (showGR);
    stereoPlot->setVisible (showStereo);
    resized();
    grPlot->repaint();
    stereoPlot->repaint();
}
