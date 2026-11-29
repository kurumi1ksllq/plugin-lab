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
