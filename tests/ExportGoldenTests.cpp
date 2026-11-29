/**
 * Export byte-golden tests (issue #119, path A approved by the user).
 *
 * The existing ExportTests.cpp cases are DATA-equivalent: they parse the JSON
 * and compare fields. That cannot detect formatting drift (whitespace, key
 * order, precision, trailing commas) — and #119's acceptance criterion is
 * "byte-equivalent", so the refactor needs a byte-level contract first.
 *
 * These goldens were captured from the pre-refactor implementation on the
 * fixtures below and must stay byte-identical through the refactor. When an
 * intentional format change lands, update the literal in the same commit and
 * say why in the commit message.
 *
 * Covered: every public *ToJSON exporter (10 of them) — freq, scan,
 * compressionFamily, grTimeline, rawCapture, dataset, harmonic,
 * compressionCurve, harmonicFamily, stereoWidth.
 *
 * Line endings: the literals are raw strings, so this file MUST be checked
 * out with LF endings (.gitattributes pins `text eol=lf`). With CRLF the
 * embedded \r\n would never match the exporter's \n and every case fails.
 *
 * Regenerating: the literals were produced by running the real exporters on
 * these exact fixtures (see the fixture helpers below).
 */
#include <catch2/catch_test_macros.hpp>

#include "../source/analysis/Export.h"
#include "../source/scan/ScanEngine.h"
#include "../source/capture/MeasurementSession.h"

namespace
{
    FreqResponse::Result makeFreqResult (double magOffset = 0.0)
    {
        FreqResponse::Result r;
        r.sampleRate = 48000.0;
        r.raw = { { 100.0, -3.0 + magOffset, 12.0 },
                  { 1000.0, 0.0 + magOffset, 0.0 },
                  { 10000.0, -6.0 + magOffset, -45.0 } };
        return r;
    }

    ScanEngine::ScanResult makeScanResult()
    {
        ScanEngine::ScanResult scan;
        scan.paramId = "gain";
        scan.paramName = "Gain";
        scan.values = { 0.0, 0.5, 1.0 };
        for (double v : scan.values)
        {
            ScanEngine::ScanResultEntry e;
            e.paramValue = v;
            e.paramValueText = juce::String (v, 2) + " dB";
            e.latencySamples = 32 + static_cast<int> (v * 100);
            e.freq = makeFreqResult (v * 12.0);
            scan.family.push_back (e);
        }
        return scan;
    }

    CompressionFamily::FamilyResult makeFamilyResult()
    {
        CompressionFamily::FamilyResult family;
        family.levelsDB = { -12.0, -6.0 };
        family.speeds = { 1.0, 2.0 };
        for (double level : family.levelsDB)
            for (double speed : family.speeds)
            {
                CompressionFamily::FamilyEntry e;
                e.inputLevelDB = level;
                e.speed = speed;
                e.curve.curve = { { level, level, 0.0 }, { level + 6.0, level + 1.0, 5.0 } };
                e.curve.fitted.ratio = 2.0;
                e.curve.fitted.thresholdDB = level;
                e.curve.fitted.kneeDB = 0.0;
                e.gr.sampleRate = 48000.0;
                e.gr.timeline = { { 0.0, -1.0 }, { 0.005, -2.0 } };
                e.gr.numPoints = static_cast<int> (e.gr.timeline.size());
                e.tau.tauAttackSec = 0.001;
                e.tau.tauReleaseSec = 0.05;
                e.tau.valid = true;
                e.valid = true;
                family.entries.push_back (e);
            }
        return family;
    }

    GainReduction::Result makeGRResult()
    {
        GainReduction::Result gr;
        gr.sampleRate = 48000.0;
        gr.timeline = { { 0.0, 0.0 }, { 0.005, -6.0 }, { 0.010, -6.0 } };
        gr.numPoints = static_cast<int> (gr.timeline.size());
        return gr;
    }

    TimeConstants::Result makeTauResult()
    {
        TimeConstants::Result tau;
        tau.tauAttackSec = 0.002;
        tau.tauReleaseSec = 0.04;
        tau.valid = true;
        return tau;
    }

    HarmonicAnalysis::Result makeGoldenHarmonicResult()
    {
        HarmonicAnalysis::Result hr;
        hr.sampleRate = 48000.0;
        hr.tones.push_back ({ 1000.0, -6.0, 0.5,
                              { { 2, 2000.0, -40.0, 0.1 }, { 3, 3000.0, -50.0, 0.05 } } });
        return hr;
    }

    CompressionCurve::Result makeGoldenCompressionCurveResult()
    {
        CompressionCurve::Result cr;
        cr.curve.push_back ({ -60.0, -60.0, 0.0 });
        cr.curve.push_back ({ -30.0, -24.0, 5.0 });
        cr.fitted.ratio = 2.0;
        cr.fitted.thresholdDB = -20.0;
        cr.fitted.kneeDB = 3.0;
        return cr;
    }

    HarmonicFamily::FamilyResult makeGoldenHarmonicFamilyResult()
    {
        HarmonicFamily::FamilyResult hf;
        hf.levelsDB = { -24.0, -6.0 };
        for (double level : hf.levelsDB)
        {
            HarmonicFamily::FamilyEntry e;
            e.inputLevelDB = level;
            HarmonicAnalysis::ToneResult tone;
            tone.fundamentalFreq = 400.0;
            tone.fundamentalDB = level;
            tone.thdPercent = (level + 24.0) * 0.5;
            tone.harmonics = { { 2, 800.0, level - 40.0, 1.0 },
                               { 3, 1200.0, level - 50.0, 0.3 } };
            e.tones.push_back (tone);
            e.valid = true;
            hf.entries.push_back (e);
        }
        return hf;
    }

    StereoAnalysis::Result makeGoldenStereoResult()
    {
        StereoAnalysis::Result sr;
        sr.sampleRate = 48000.0;
        sr.valid = true;
        sr.midResponse = { { 100.0, -1.5, 12.0 }, { 1000.0, 0.25, -3.0 } };
        sr.sideResponse = { { 100.0, -4.5, 7.0 }, { 1000.0, 3.75, 1.0 } };
        sr.correlation = { { 100.0, 0.875 }, { 1000.0, 0.5 } };
        sr.widthDB = { { 100.0, 3.0 }, { 1000.0, -3.5 } };
        return sr;
    }

    Export::Context makeGoldenContext()
    {
        Export::Context ctx;
        ctx.pluginName = "UnitTest";
        ctx.classId = "com.example.golden";
        ctx.latencySamples = 64;
        ctx.sampleRate = 48000.0;
        ctx.blockSize = 512;
        return ctx;
    }

    /** Every conditional context field lit at once: paramSnapshot, a
     *  non-default excitation, and all six optional source fields — so
     *  appendSourceBlock's conditional-comma path is inside the byte
     *  contract (axis-1 review: the default-only fixture left it
     *  uncovered). */
    Export::Context makeGoldenFullContext()
    {
        Export::Context ctx = makeGoldenContext();
        ctx.paramSnapshot = "{\"gain\": 0.5}";
        ctx.excitation = "mls";
        ctx.source.type = "file";
        ctx.source.filePath = "C:/samples/take01.wav";
        ctx.source.sourceSampleRate = 44100.0;
        ctx.source.resampleRatio = 1.08843537;
        ctx.source.durationSec = 17.0;
        ctx.source.noiseType = "pink";
        ctx.source.seed = 42;
        return ctx;
    }

    /** Scan family carrying harmonic results — exercises the
     *  appendScanFamily harmonic branch (moved out of scanToJSON). */
    ScanEngine::ScanResult makeGoldenScanHarmonic()
    {
        auto scan = makeScanResult();
        for (auto& e : scan.family)
        {
            e.harmonic.sampleRate = 48000.0;
            e.harmonic.tones.push_back ({ 1000.0, -6.0, 0.5, { { 2, 2000.0, -40.0, 0.1 } } });
        }
        return scan;
    }

    /** Scan family carrying compression curves — the other moved branch. */
    ScanEngine::ScanResult makeGoldenScanCompression()
    {
        auto scan = makeScanResult();
        for (auto& e : scan.family)
        {
            e.compression.curve = { { -60.0, -60.0, 0.0 }, { -30.0, -24.0, 5.0 } };
            e.compression.fitted.ratio = 2.0;
            e.compression.fitted.thresholdDB = -20.0;
            e.compression.fitted.kneeDB = 3.0;
        }
        return scan;
    }
}

//==============================================================================
// Golden literals — captured pre-refactor (#119). Byte-identical required.
//==============================================================================

static const char* const kGoldenFreq = R"GOLDEN({
  "type": "frequency_response",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "sample_rate": 48000,
  "measurement": {
    "sample_rate": 48000,
    "block_size": 512
  },
  "parameter_snapshot": {},
  "source": {
    "type": "signal"
  },
  "raw": [
    {"f": 100.0, "mag": -3.00, "phase": 12.00},
    {"f": 1000.0, "mag": 0.00, "phase": 0.00},
    {"f": 10000.0, "mag": -6.00, "phase": -45.00}
  ],
  "smoothed_1_12": [
  ],
  "smoothed_1_3": [
  ]
}
)GOLDEN";

static const char* const kGoldenScan = R"GOLDEN({
  "type": "scan",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"]
  },
  "family": [
    {
      "param_value_normalized": 0.000000,
      "param_value_text": "0.00 dB",
      "latency_samples": 32,
      "result": {
        "raw": [
          {"f": 100.0, "mag": -3.00, "phase": 12.00},
          {"f": 1000.0, "mag": 0.00, "phase": 0.00},
          {"f": 10000.0, "mag": -6.00, "phase": -45.00}
        ],
        "smoothed_1_12": [
        ],
        "smoothed_1_3": [
        ]
      }
    },
    {
      "param_value_normalized": 0.500000,
      "param_value_text": "0.50 dB",
      "latency_samples": 82,
      "result": {
        "raw": [
          {"f": 100.0, "mag": 3.00, "phase": 12.00},
          {"f": 1000.0, "mag": 6.00, "phase": 0.00},
          {"f": 10000.0, "mag": 0.00, "phase": -45.00}
        ],
        "smoothed_1_12": [
        ],
        "smoothed_1_3": [
        ]
      }
    },
    {
      "param_value_normalized": 1.000000,
      "param_value_text": "1.00 dB",
      "latency_samples": 132,
      "result": {
        "raw": [
          {"f": 100.0, "mag": 9.00, "phase": 12.00},
          {"f": 1000.0, "mag": 12.00, "phase": 0.00},
          {"f": 10000.0, "mag": 6.00, "phase": -45.00}
        ],
        "smoothed_1_12": [
        ],
        "smoothed_1_3": [
        ]
      }
    }
  ]
}
)GOLDEN";

static const char* const kGoldenCompFam = R"GOLDEN({
  "type": "compression_family",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "family": [
    {
      "input_level_db": -12.00,
      "speed": 1.00,
      "curve": [
        {"input_db": -12.00, "output_db": -12.00, "gr_db": 0.00},
        {"input_db": -6.00, "output_db": -11.00, "gr_db": 5.00}
      ],
      "fitted": {
        "ratio": 2.00,
        "threshold_db": -12.00,
        "knee_db": 0.00
      },
      "gr": {
        "sample_rate": 48000.0,
        "num_points": 2,
        "timeline": [
          {"t": 0.0000, "gr_db": -1.00},
          {"t": 0.0050, "gr_db": -2.00}
        ]
      },
      "tau": {
        "attack_sec": 0.001000,
        "release_sec": 0.050000
      }
    },
    {
      "input_level_db": -12.00,
      "speed": 2.00,
      "curve": [
        {"input_db": -12.00, "output_db": -12.00, "gr_db": 0.00},
        {"input_db": -6.00, "output_db": -11.00, "gr_db": 5.00}
      ],
      "fitted": {
        "ratio": 2.00,
        "threshold_db": -12.00,
        "knee_db": 0.00
      },
      "gr": {
        "sample_rate": 48000.0,
        "num_points": 2,
        "timeline": [
          {"t": 0.0000, "gr_db": -1.00},
          {"t": 0.0050, "gr_db": -2.00}
        ]
      },
      "tau": {
        "attack_sec": 0.001000,
        "release_sec": 0.050000
      }
    },
    {
      "input_level_db": -6.00,
      "speed": 1.00,
      "curve": [
        {"input_db": -6.00, "output_db": -6.00, "gr_db": 0.00},
        {"input_db": 0.00, "output_db": -5.00, "gr_db": 5.00}
      ],
      "fitted": {
        "ratio": 2.00,
        "threshold_db": -6.00,
        "knee_db": 0.00
      },
      "gr": {
        "sample_rate": 48000.0,
        "num_points": 2,
        "timeline": [
          {"t": 0.0000, "gr_db": -1.00},
          {"t": 0.0050, "gr_db": -2.00}
        ]
      },
      "tau": {
        "attack_sec": 0.001000,
        "release_sec": 0.050000
      }
    },
    {
      "input_level_db": -6.00,
      "speed": 2.00,
      "curve": [
        {"input_db": -6.00, "output_db": -6.00, "gr_db": 0.00},
        {"input_db": 0.00, "output_db": -5.00, "gr_db": 5.00}
      ],
      "fitted": {
        "ratio": 2.00,
        "threshold_db": -6.00,
        "knee_db": 0.00
      },
      "gr": {
        "sample_rate": 48000.0,
        "num_points": 2,
        "timeline": [
          {"t": 0.0000, "gr_db": -1.00},
          {"t": 0.0050, "gr_db": -2.00}
        ]
      },
      "tau": {
        "attack_sec": 0.001000,
        "release_sec": 0.050000
      }
    }
  ]
}
)GOLDEN";

static const char* const kGoldenGr = R"GOLDEN({
  "type": "gr_timeline",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "gr": {
    "sample_rate": 48000.0,
    "num_points": 3,
    "timeline": [
      {"t": 0.0000, "gr_db": 0.00},
      {"t": 0.0050, "gr_db": -6.00},
      {"t": 0.0100, "gr_db": -6.00}
    ]
  },
  "tau": {
    "attack_sec": 0.002000,
    "release_sec": 0.040000,
    "valid": true,
    "attack_by_level": [],
    "release_by_level": []
  }
}
)GOLDEN";

static const char* const kGoldenRaw = R"GOLDEN({
  "type": "raw_capture",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "parameter_snapshot": {},
  "source": {
    "type": "signal"
  },
  "samples": 48000,
  "sample_rate": 48000,
  "block_size": 256
}
)GOLDEN";

static const char* const kGoldenDataset = R"GOLDEN({
  "type": "dataset",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "note": "golden note",
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"],
    "family": [
      {
        "param_value_normalized": 0.000000,
        "param_value_text": "0.00 dB",
        "latency_samples": 32,
        "result": {
          "raw": [
            {"f": 100.0, "mag": -3.00, "phase": 12.00},
            {"f": 1000.0, "mag": 0.00, "phase": 0.00},
            {"f": 10000.0, "mag": -6.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      },
      {
        "param_value_normalized": 0.500000,
        "param_value_text": "0.50 dB",
        "latency_samples": 82,
        "result": {
          "raw": [
            {"f": 100.0, "mag": 3.00, "phase": 12.00},
            {"f": 1000.0, "mag": 6.00, "phase": 0.00},
            {"f": 10000.0, "mag": 0.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      },
      {
        "param_value_normalized": 1.000000,
        "param_value_text": "1.00 dB",
        "latency_samples": 132,
        "result": {
          "raw": [
            {"f": 100.0, "mag": 9.00, "phase": 12.00},
            {"f": 1000.0, "mag": 12.00, "phase": 0.00},
            {"f": 10000.0, "mag": 6.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      }
    ]
  },
  "compression_family": {
    "family": [
      {
        "input_level_db": -12.00,
        "speed": 1.00,
        "curve": [
          {"input_db": -12.00, "output_db": -12.00, "gr_db": 0.00},
          {"input_db": -6.00, "output_db": -11.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -12.00,
          "knee_db": 0.00
        },
        "gr": {
          "sample_rate": 48000.0,
          "num_points": 2,
          "timeline": [
            {"t": 0.0000, "gr_db": -1.00},
            {"t": 0.0050, "gr_db": -2.00}
          ]
        },
        "tau": {
          "attack_sec": 0.001000,
          "release_sec": 0.050000
        }
      },
      {
        "input_level_db": -12.00,
        "speed": 2.00,
        "curve": [
          {"input_db": -12.00, "output_db": -12.00, "gr_db": 0.00},
          {"input_db": -6.00, "output_db": -11.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -12.00,
          "knee_db": 0.00
        },
        "gr": {
          "sample_rate": 48000.0,
          "num_points": 2,
          "timeline": [
            {"t": 0.0000, "gr_db": -1.00},
            {"t": 0.0050, "gr_db": -2.00}
          ]
        },
        "tau": {
          "attack_sec": 0.001000,
          "release_sec": 0.050000
        }
      },
      {
        "input_level_db": -6.00,
        "speed": 1.00,
        "curve": [
          {"input_db": -6.00, "output_db": -6.00, "gr_db": 0.00},
          {"input_db": 0.00, "output_db": -5.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -6.00,
          "knee_db": 0.00
        },
        "gr": {
          "sample_rate": 48000.0,
          "num_points": 2,
          "timeline": [
            {"t": 0.0000, "gr_db": -1.00},
            {"t": 0.0050, "gr_db": -2.00}
          ]
        },
        "tau": {
          "attack_sec": 0.001000,
          "release_sec": 0.050000
        }
      },
      {
        "input_level_db": -6.00,
        "speed": 2.00,
        "curve": [
          {"input_db": -6.00, "output_db": -6.00, "gr_db": 0.00},
          {"input_db": 0.00, "output_db": -5.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -6.00,
          "knee_db": 0.00
        },
        "gr": {
          "sample_rate": 48000.0,
          "num_points": 2,
          "timeline": [
            {"t": 0.0000, "gr_db": -1.00},
            {"t": 0.0050, "gr_db": -2.00}
          ]
        },
        "tau": {
          "attack_sec": 0.001000,
          "release_sec": 0.050000
        }
      }
    ]
  },
  "gr_timeline": {
    "gr": {
      "sample_rate": 48000.0,
      "num_points": 3,
      "timeline": [
        {"t": 0.0000, "gr_db": 0.00},
        {"t": 0.0050, "gr_db": -6.00},
        {"t": 0.0100, "gr_db": -6.00}
      ]
    },
    "tau": {
      "attack_sec": 0.002000,
      "release_sec": 0.040000,
      "valid": true,
      "attack_by_level": [],
      "release_by_level": []
    }
  }
}
)GOLDEN";

static const char* const kGoldenHarmonic = R"GOLDEN({
  "type": "harmonic_analysis",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "sample_rate": 48000,
  "measurement": {
    "sample_rate": 48000,
    "block_size": 512
  },
  "parameter_snapshot": {},
  "source": {
    "type": "signal"
  },
  "tones": [
    {
      "fundamental_hz": 1000.0,
      "fundamental_db": -6.00,
      "thd_percent": 0.5000,
      "harmonics": [
        {"order": 2, "freq": 2000.0, "mag_db": -40.00, "percent": 0.1000},
        {"order": 3, "freq": 3000.0, "mag_db": -50.00, "percent": 0.0500}
      ]
    }
  ]
}
)GOLDEN";

static const char* const kGoldenCompCurve = R"GOLDEN({
  "type": "compression_curve",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "sample_rate": 48000,
  "measurement": {
    "sample_rate": 48000,
    "block_size": 512
  },
  "parameter_snapshot": {},
  "source": {
    "type": "signal"
  },
  "curve": [
    {"input_db": -60.00, "output_db": -60.00, "gr_db": 0.00},
    {"input_db": -30.00, "output_db": -24.00, "gr_db": 5.00}
  ],
  "fitted": {
    "ratio": 2.00,
    "threshold_db": -20.00,
    "knee_db": 3.00
  }
}
)GOLDEN";

static const char* const kGoldenHarmFam = R"GOLDEN({
  "type": "nonlinear_family",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "family": [
    {
      "input_level_db": -24.00,
      "valid": true,
      "tones": [
        {
          "fundamental_hz": 400.0,
          "fundamental_db": -24.00,
          "thd_percent": 0.0000,
          "harmonics": [
            {"order": 2, "freq": 800.0, "mag_db": -64.00, "percent": 1.0000},
            {"order": 3, "freq": 1200.0, "mag_db": -74.00, "percent": 0.3000}
          ]
        }
      ]
    },
    {
      "input_level_db": -6.00,
      "valid": true,
      "tones": [
        {
          "fundamental_hz": 400.0,
          "fundamental_db": -6.00,
          "thd_percent": 9.0000,
          "harmonics": [
            {"order": 2, "freq": 800.0, "mag_db": -46.00, "percent": 1.0000},
            {"order": 3, "freq": 1200.0, "mag_db": -56.00, "percent": 0.3000}
          ]
        }
      ]
    }
  ]
}
)GOLDEN";

static const char* const kGoldenStereo = R"GOLDEN({
  "type": "stereo_width",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "mid_response": [
    {"f": 100.0, "mag": -1.50, "phase": 12.00},
    {"f": 1000.0, "mag": 0.25, "phase": -3.00}
  ],
  "side_response": [
    {"f": 100.0, "mag": -4.50, "phase": 7.00},
    {"f": 1000.0, "mag": 3.75, "phase": 1.00}
  ],
  "correlation": [
    {"f": 100.0, "rho": 0.8750},
    {"f": 1000.0, "rho": 0.5000}
  ],
  "width_db": [
    {"f": 100.0, "width_db": 3.00},
    {"f": 1000.0, "width_db": -3.50}
  ]
}
)GOLDEN";

static const char* const kGoldenFreqFullContext = R"GOLDEN({
  "type": "frequency_response",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "sample_rate": 48000,
  "measurement": {
    "sample_rate": 48000,
    "block_size": 512,
    "excitation": "mls"
  },
  "parameter_snapshot": {"gain": 0.5},
  "source": {
    "type": "file",
    "file_path": "C:/samples/take01.wav",
    "sample_rate": 44100,
    "resample_ratio": 1.08844,
    "duration_sec": 17,
    "noise_type": "pink",
    "seed": 42
  },
  "raw": [
    {"f": 100.0, "mag": -3.00, "phase": 12.00},
    {"f": 1000.0, "mag": 0.00, "phase": 0.00},
    {"f": 10000.0, "mag": -6.00, "phase": -45.00}
  ],
  "smoothed_1_12": [
  ],
  "smoothed_1_3": [
  ]
}
)GOLDEN";

static const char* const kGoldenRawFullContext = R"GOLDEN({
  "type": "raw_capture",
  "plugin": "UnitTest",
  "class_id": "com.example.golden",
  "latency_samples": 64,
  "parameter_snapshot": {"gain": 0.5},
  "source": {
    "type": "file",
    "file_path": "C:/samples/take01.wav",
    "sample_rate": 44100,
    "resample_ratio": 1.08844,
    "duration_sec": 17,
    "noise_type": "pink",
    "seed": 42
  },
  "samples": 48000,
  "sample_rate": 48000,
  "block_size": 256
}
)GOLDEN";

static const char* const kGoldenScanHarmonic = R"GOLDEN({
  "type": "scan",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"]
  },
  "family": [
    {
      "param_value_normalized": 0.000000,
      "param_value_text": "0.00 dB",
      "latency_samples": 32,
      "result": {
        "tones": [
          {
            "fundamental_hz": 1000.0,
            "fundamental_db": -6.00,
            "thd_percent": 0.5000,
            "harmonics": [
              {"order": 2, "freq": 2000.0, "mag_db": -40.00, "percent": 0.1000}
            ]
          }
        ]
      }
    },
    {
      "param_value_normalized": 0.500000,
      "param_value_text": "0.50 dB",
      "latency_samples": 82,
      "result": {
        "tones": [
          {
            "fundamental_hz": 1000.0,
            "fundamental_db": -6.00,
            "thd_percent": 0.5000,
            "harmonics": [
              {"order": 2, "freq": 2000.0, "mag_db": -40.00, "percent": 0.1000}
            ]
          }
        ]
      }
    },
    {
      "param_value_normalized": 1.000000,
      "param_value_text": "1.00 dB",
      "latency_samples": 132,
      "result": {
        "tones": [
          {
            "fundamental_hz": 1000.0,
            "fundamental_db": -6.00,
            "thd_percent": 0.5000,
            "harmonics": [
              {"order": 2, "freq": 2000.0, "mag_db": -40.00, "percent": 0.1000}
            ]
          }
        ]
      }
    }
  ]
}
)GOLDEN";

static const char* const kGoldenScanCompression = R"GOLDEN({
  "type": "scan",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"]
  },
  "family": [
    {
      "param_value_normalized": 0.000000,
      "param_value_text": "0.00 dB",
      "latency_samples": 32,
      "result": {
        "curve": [
          {"input_db": -60.00, "output_db": -60.00, "gr_db": 0.00},
          {"input_db": -30.00, "output_db": -24.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -20.00,
          "knee_db": 3.00
        }
      }
    },
    {
      "param_value_normalized": 0.500000,
      "param_value_text": "0.50 dB",
      "latency_samples": 82,
      "result": {
        "curve": [
          {"input_db": -60.00, "output_db": -60.00, "gr_db": 0.00},
          {"input_db": -30.00, "output_db": -24.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -20.00,
          "knee_db": 3.00
        }
      }
    },
    {
      "param_value_normalized": 1.000000,
      "param_value_text": "1.00 dB",
      "latency_samples": 132,
      "result": {
        "curve": [
          {"input_db": -60.00, "output_db": -60.00, "gr_db": 0.00},
          {"input_db": -30.00, "output_db": -24.00, "gr_db": 5.00}
        ],
        "fitted": {
          "ratio": 2.00,
          "threshold_db": -20.00,
          "knee_db": 3.00
        }
      }
    }
  ]
}
)GOLDEN";

static const char* const kGoldenDatasetAll = R"GOLDEN({
  "type": "dataset",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "note": "everything",
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"],
    "family": [
      {
        "param_value_normalized": 0.000000,
        "param_value_text": "0.00 dB",
        "latency_samples": 32,
        "result": {
          "raw": [
            {"f": 100.0, "mag": -3.00, "phase": 12.00},
            {"f": 1000.0, "mag": 0.00, "phase": 0.00},
            {"f": 10000.0, "mag": -6.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      },
      {
        "param_value_normalized": 0.500000,
        "param_value_text": "0.50 dB",
        "latency_samples": 82,
        "result": {
          "raw": [
            {"f": 100.0, "mag": 3.00, "phase": 12.00},
            {"f": 1000.0, "mag": 6.00, "phase": 0.00},
            {"f": 10000.0, "mag": 0.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      },
      {
        "param_value_normalized": 1.000000,
        "param_value_text": "1.00 dB",
        "latency_samples": 132,
        "result": {
          "raw": [
            {"f": 100.0, "mag": 9.00, "phase": 12.00},
            {"f": 1000.0, "mag": 12.00, "phase": 0.00},
            {"f": 10000.0, "mag": 6.00, "phase": -45.00}
          ],
          "smoothed_1_12": [
          ],
          "smoothed_1_3": [
          ]
        }
      }
    ]
  },
  "nonlinear_family": {
    "family": [
      {
        "input_level_db": -24.00,
        "valid": true,
        "tones": [
          {
            "fundamental_hz": 400.0,
            "fundamental_db": -24.00,
            "thd_percent": 0.0000,
            "harmonics": [
              {"order": 2, "freq": 800.0, "mag_db": -64.00, "percent": 1.0000}
            ]
          }
        ]
      }
    ]
  },
  "frequency_response": {
    "raw": [
      {"f": 100.0, "mag": -3.00, "phase": 12.00},
      {"f": 1000.0, "mag": 0.00, "phase": 0.00},
      {"f": 10000.0, "mag": -6.00, "phase": -45.00}
    ],
    "smoothed_1_12": [
    ],
    "smoothed_1_3": [
    ]
  },
  "harmonic": {
    "tones": [
      {
        "fundamental_hz": 1000.0,
        "fundamental_db": -6.00,
        "thd_percent": 0.5000,
        "harmonics": [
          {"order": 2, "freq": 2000.0, "mag_db": -40.00, "percent": 0.1000}
        ]
      }
    ]
  },
  "compression": {
    "curve": [
      {"input_db": -60.00, "output_db": -60.00, "gr_db": 0.00}
    ],
    "fitted": {
      "ratio": 2.00,
      "threshold_db": 0.00,
      "knee_db": 0.00
    }
  },
  "stereo_width": {
    "mid_response": [
      {"f": 100.0, "mag": -1.50, "phase": 12.00}
    ],
    "side_response": [
      {"f": 100.0, "mag": -4.50, "phase": 7.00}
    ],
    "correlation": [
      {"f": 100.0, "rho": 0.8750}
    ],
    "width_db": [
      {"f": 100.0, "width_db": 3.00}
    ]
  }
}
)GOLDEN";

static const char* const kGoldenDatasetGrNoTau = R"GOLDEN({
  "type": "dataset",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "gr_timeline": {
    "gr": {
      "sample_rate": 48000.0,
      "num_points": 3,
      "timeline": [
        {"t": 0.0000, "gr_db": 0.00},
        {"t": 0.0050, "gr_db": -6.00},
        {"t": 0.0100, "gr_db": -6.00}
      ]
    }
  }
}
)GOLDEN";

static const char* const kGoldenScanGrEmpty = R"GOLDEN({
  "type": "scan",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"]
  },
  "family": [
    {
      "param_value_normalized": 0.000000,
      "param_value_text": "0.00 dB",
      "latency_samples": 32,
      "result": {

      }
    },
    {
      "param_value_normalized": 0.500000,
      "param_value_text": "0.50 dB",
      "latency_samples": 82,
      "result": {

      }
    },
    {
      "param_value_normalized": 1.000000,
      "param_value_text": "1.00 dB",
      "latency_samples": 132,
      "result": {

      }
    }
  ]
}
)GOLDEN";

static const char* const kGoldenScanStereoEmpty = R"GOLDEN({
  "type": "scan",
  "context": {
    "plugin": "UnitTest",
    "class_id": "com.example.golden",
    "latency_samples": 64,
    "sample_rate": 48000,
    "measurement": {
      "sample_rate": 48000,
      "block_size": 512
    },
    "parameter_snapshot": {},
    "source": {
      "type": "signal"
    }
  },
  "scan": {
    "param_id": "gain",
    "param_name": "Gain",
    "values": [0.000000, 0.500000, 1.000000],
    "param_texts": ["0.00 dB", "0.50 dB", "1.00 dB"]
  },
  "family": [
    {
      "param_value_normalized": 0.000000,
      "param_value_text": "0.00 dB",
      "latency_samples": 32,
      "result": {

      }
    },
    {
      "param_value_normalized": 0.500000,
      "param_value_text": "0.50 dB",
      "latency_samples": 82,
      "result": {

      }
    },
    {
      "param_value_normalized": 1.000000,
      "param_value_text": "1.00 dB",
      "latency_samples": 132,
      "result": {

      }
    }
  ]
}
)GOLDEN";

//==============================================================================
// Byte-golden cases
//==============================================================================

TEST_CASE ("golden: freqResponseToJSON output is byte-identical", "[export][golden][freq]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::freqResponseToJSON (makeFreqResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenFreq));
}

TEST_CASE ("golden: scanToJSON output is byte-identical", "[export][golden][scan]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::scanToJSON (makeScanResult(),
                                          MeasurementSession::Type::frequencyResponse, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenScan));
}

TEST_CASE ("golden: compressionFamilyToJSON output is byte-identical", "[export][golden][compression-family]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::compressionFamilyToJSON (makeFamilyResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenCompFam));
}

TEST_CASE ("golden: grTimelineToJSON output is byte-identical", "[export][golden][gr]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::grTimelineToJSON (makeGRResult(), makeTauResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenGr));
}

TEST_CASE ("golden: rawCaptureToJSON output is byte-identical", "[export][golden][raw]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::rawCaptureToJSON (48000, 48000.0, 256, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenRaw));
}

TEST_CASE ("golden: datasetToJSON output is byte-identical", "[export][golden][dataset]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();
    auto scan = makeScanResult();
    auto family = makeFamilyResult();
    auto gr = makeGRResult();
    auto tau = makeTauResult();

    Export::Dataset ds;
    ds.scan = &scan;
    ds.scanType = MeasurementSession::Type::frequencyResponse;
    ds.compressionFamily = &family;
    ds.grTimeline = &gr;
    ds.grTau = &tau;
    ds.measurementNote = "golden note";

    // ---- Act ----
    const auto json = Export::datasetToJSON (ds, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenDataset));
}

TEST_CASE ("golden: harmonicAnalysisToJSON output is byte-identical", "[export][golden][harmonic]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::harmonicAnalysisToJSON (makeGoldenHarmonicResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenHarmonic));
}

TEST_CASE ("golden: compressionCurveToJSON output is byte-identical", "[export][golden][compression-curve]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::compressionCurveToJSON (makeGoldenCompressionCurveResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenCompCurve));
}

TEST_CASE ("golden: harmonicFamilyToJSON output is byte-identical", "[export][golden][harmonic-family]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::harmonicFamilyToJSON (makeGoldenHarmonicFamilyResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenHarmFam));
}

TEST_CASE ("golden: stereoWidthToJSON output is byte-identical", "[export][golden][stereo]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::stereoWidthToJSON (makeGoldenStereoResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenStereo));
}

TEST_CASE ("golden: freqResponseToJSON with a fully-populated context is byte-identical",
           "[export][golden][freq][full-context]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenFullContext();

    // ---- Act ----
    const auto json = Export::freqResponseToJSON (makeFreqResult(), ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenFreqFullContext));
}

TEST_CASE ("golden: rawCaptureToJSON with a fully-populated context is byte-identical",
           "[export][golden][raw][full-context]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenFullContext();

    // ---- Act ----
    const auto json = Export::rawCaptureToJSON (48000, 48000.0, 256, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenRawFullContext));
}

TEST_CASE ("golden: scanToJSON with harmonic results is byte-identical",
           "[export][golden][scan][harmonic]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::scanToJSON (makeGoldenScanHarmonic(),
                                          MeasurementSession::Type::harmonicAnalysis, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenScanHarmonic));
}

TEST_CASE ("golden: scanToJSON with compression results is byte-identical",
           "[export][golden][scan][compression]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::scanToJSON (makeGoldenScanCompression(),
                                          MeasurementSession::Type::compressionCurve, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenScanCompression));
}

TEST_CASE ("golden: datasetToJSON with every block filled is byte-identical",
           "[export][golden][dataset][all-blocks]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();
    auto scan = makeScanResult();
    auto freq = makeFreqResult();
    auto harmonic = HarmonicAnalysis::Result {};
    harmonic.sampleRate = 48000.0;
    harmonic.tones.push_back ({ 1000.0, -6.0, 0.5, { { 2, 2000.0, -40.0, 0.1 } } });
    auto compression = CompressionCurve::Result {};
    compression.curve = { { -60.0, -60.0, 0.0 } };
    compression.fitted.ratio = 2.0;
    auto nonlinear = HarmonicFamily::FamilyResult {};
    nonlinear.levelsDB = { -24.0 };
    {
        HarmonicFamily::FamilyEntry e;
        e.inputLevelDB = -24.0;
        HarmonicAnalysis::ToneResult tone;
        tone.fundamentalFreq = 400.0;
        tone.fundamentalDB = -24.0;
        tone.thdPercent = 0.0;
        tone.harmonics = { { 2, 800.0, -64.0, 1.0 } };
        e.tones.push_back (tone);
        e.valid = true;
        nonlinear.entries.push_back (e);
    }
    auto stereo = StereoAnalysis::Result {};
    stereo.sampleRate = 48000.0;
    stereo.valid = true;
    stereo.midResponse = { { 100.0, -1.5, 12.0 } };
    stereo.sideResponse = { { 100.0, -4.5, 7.0 } };
    stereo.correlation = { { 100.0, 0.875 } };
    stereo.widthDB = { { 100.0, 3.0 } };

    Export::Dataset ds;
    ds.scan = &scan;
    ds.scanType = MeasurementSession::Type::frequencyResponse;
    ds.freq = &freq;
    ds.harmonic = &harmonic;
    ds.compression = &compression;
    ds.nonlinearFamily = &nonlinear;
    ds.stereo = &stereo;
    ds.measurementNote = "everything";

    // ---- Act ----
    const auto json = Export::datasetToJSON (ds, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenDatasetAll));
}

TEST_CASE ("golden: datasetToJSON with grTimeline but no tau is byte-identical",
           "[export][golden][dataset][gr-no-tau]")
{
    // ---- Arrange ----
    const auto ctx = makeGoldenContext();
    auto gr = makeGRResult();

    Export::Dataset ds;
    ds.grTimeline = &gr;
    // grTau intentionally left null — this is the else branch the refactor
    // touched (no tau means no tau block, and the comma before it must go).

    // ---- Act ----
    const auto json = Export::datasetToJSON (ds, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenDatasetGrNoTau));
}

TEST_CASE ("golden: scanToJSON grTimeline defensive branch is byte-identical",
           "[export][golden][scan][defensive]")
{
    // ---- Arrange ----
    // The scan command rejects gr_timeline, but scanToJSON is public API.
    // Before #119 this branch emitted INVALID JSON ("result": \n      }):
    // the old dropLastCharacters(2) truncated the opening brace. The
    // refactor's endsWith guard fixed it — this golden locks the fixed bytes
    // so the change is not silent (axis-1 review, undeclared change).
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::scanToJSON (makeScanResult(),
                                          MeasurementSession::Type::grTimeline, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenScanGrEmpty));
    REQUIRE (! juce::JSON::parse (json).isUndefined());   // must stay valid JSON
}

TEST_CASE ("golden: scanToJSON stereoWidth defensive branch is byte-identical",
           "[export][golden][scan][defensive]")
{
    // ---- Arrange ----
    // Same story as the grTimeline branch above (issue #119).
    const auto ctx = makeGoldenContext();

    // ---- Act ----
    const auto json = Export::scanToJSON (makeScanResult(),
                                          MeasurementSession::Type::stereoWidth, ctx);

    // ---- Assert ----
    REQUIRE (json == juce::String (kGoldenScanStereoEmpty));
    REQUIRE (! juce::JSON::parse (json).isUndefined());
}
