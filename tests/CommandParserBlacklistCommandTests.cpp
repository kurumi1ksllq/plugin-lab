/**
 * CommandParser blacklistPlugin tests (issue #135 — #92 path B).
 *
 * A runtime hook to register a plugin path into the persistent blacklist:
 * the missing entry point for hosting suspected host-killers (UADx 1176)
 * in the child process without hand-editing pluginlist.xml (#92). Same
 * persistence semantics as the child onCrash handler (Main.cpp): register
 * + saveCache immediately, idempotent. Not a control command — served on
 * the worker like setParam.
 */
#include <catch2/catch_test_macros.hpp>

#include <atomic>

#include "../source/ipc/CommandParser.h"
#include "../source/ipc/Protocol.h"
#include "../source/host/PluginManager.h"

//==============================================================================
// Helpers (mirror CommandParserTests.cpp)
//==============================================================================

namespace
{
    /** Ensure the JUCE MessageManager exists (auto-created in console apps). */
    void ensureMessageManager()
    {
        juce::MessageManager::getInstance();
    }

    /** Flush any pending MessageManager callbacks queued via callAsync
        (CommandParserTests.cpp precedent). */
    void flushMessageManager (int timeoutMs = 100)
    {
        juce::MessageManager::getInstance()->runDispatchLoopUntil (timeoutMs);
    }

    /** Per-test cache isolation (PluginManagerTests TempCacheDir pattern):
        blacklistPlugin persists via saveCache() — without redirecting the
        cache file every registration would overwrite the developer's real
        %APPDATA%/PluginLab/pluginlist.xml (ChildHostParity precedent:
        "saveCache on timeout must not touch the real cache"). */
    class TempCacheDir
    {
    public:
        TempCacheDir()
        {
            dir = juce::File::getSpecialLocation (juce::File::SpecialLocationType::tempDirectory)
                      .getChildFile ("pluginlab_blacklist_cmd_test");
            dir.deleteRecursively();
            dir.createDirectory();
        }

        ~TempCacheDir() { dir.deleteRecursively(); }

        juce::File cacheFile() const { return dir.getChildFile ("pluginlist.xml"); }
        juce::File dir;
    };
}

//==============================================================================
// Error branches
//==============================================================================

TEST_CASE ("CommandParser: blacklistPlugin without path fails with path required",
           "[commandparser][blacklistPlugin]")
{
    ensureMessageManager();

    // ---- Arrange ----
    PluginManager pm;
    CommandParser parser;
    parser.setPluginManager (&pm);

    // ---- Act ----
    auto response = parser.handleCommand (R"({"cmd":"blacklistPlugin"})");

    // ---- Assert ----
    REQUIRE (response.contains ("\"ok\":false"));
    REQUIRE (response.contains ("path required"));
}

TEST_CASE ("CommandParser: blacklistPlugin without a plugin manager fails",
           "[commandparser][blacklistPlugin]")
{
    ensureMessageManager();

    // ---- Arrange ----
    CommandParser parser;   // no setPluginManager

    // ---- Act ----
    auto response = parser.handleCommand (R"({"cmd":"blacklistPlugin","path":"C:\fake\Killer.vst3"})");

    // ---- Assert ----
    REQUIRE (response.contains ("\"ok\":false"));
    REQUIRE (response.contains ("no plugin manager"));
}

//==============================================================================
// Registration behaviour
//==============================================================================

TEST_CASE ("CommandParser: blacklistPlugin registers and reports ok",
           "[commandparser][blacklistPlugin]")
{
    ensureMessageManager();

    TempCacheDir tmp;
    PluginManager pm;
    pm.setCacheFile (tmp.cacheFile());
    CommandParser parser;
    parser.setPluginManager (&pm);

    auto response = parser.handleCommand (
        R"({"cmd":"blacklistPlugin","path":"UADx 1176.vst3"})");

    REQUIRE (response.contains ("\"ok\":true"));
    REQUIRE (response.contains ("\"blacklisted\":true"));
    REQUIRE (response.contains ("\"name\":\"UADx 1176\""));
}

TEST_CASE ("CommandParser: blacklistPlugin registration is visible to getScanStatus and loadPlugin",
           "[commandparser][blacklistPlugin]")
{
    ensureMessageManager();

    // ---- Arrange ----
    TempCacheDir tmp;
    PluginManager pm;
    pm.setCacheFile (tmp.cacheFile());
    CommandParser parser;
    parser.setPluginManager (&pm);

    std::atomic<bool> callbackFired { false };
    juce::PluginDescription capturedDesc;
    parser.setLoadPluginCallback ([&] (const juce::PluginDescription& d) {
        callbackFired.store (true);
        capturedDesc = d;
    });

    // Baseline: empty blacklist.
    auto before = parser.handleCommand (R"({"cmd":"getScanStatus"})");
    REQUIRE (before.contains ("\"blacklisted\":0"));

    // ---- Act ----
    auto reg = parser.handleCommand (
        R"({"cmd":"blacklistPlugin","path":"Blacklisted.vst3"})");

    // ---- Assert ----
    REQUIRE (reg.contains ("\"ok\":true"));

    // The count moved (routing consumed the entry).
    auto after = parser.handleCommand (R"({"cmd":"getScanStatus"})");
    REQUIRE (after.contains ("\"blacklisted\":1"));

    // loadPlugin now addresses it through the blacklist fallback with
    // blacklisted:true — the same evidence chain #92's runbook relies on.
    auto load = parser.handleCommand (R"({"cmd":"loadPlugin","path":"Blacklisted"})");
    REQUIRE (load.contains ("\"ok\":true"));
    REQUIRE (load.contains ("\"blacklisted\":true"));

    // The fallback really dispatches through loadPluginCallback (async,
    // message thread) — flush and confirm, mirroring the sister file.
    flushMessageManager (200);
    REQUIRE (callbackFired.load());
    REQUIRE (capturedDesc.fileOrIdentifier == "Blacklisted.vst3");
}

TEST_CASE ("CommandParser: blacklistPlugin is idempotent for the same path",
           "[commandparser][blacklistPlugin]")
{
    ensureMessageManager();

    TempCacheDir tmp;
    PluginManager pm;
    pm.setCacheFile (tmp.cacheFile());
    CommandParser parser;
    parser.setPluginManager (&pm);

    parser.handleCommand (R"({"cmd":"blacklistPlugin","path":"C:\plugins\Dup.vst3"})");
    auto second = parser.handleCommand (R"({"cmd":"blacklistPlugin","path":"C:\plugins\Dup.vst3"})");

    REQUIRE (second.contains ("\"ok\":true"));
    // Still exactly one entry.
    auto status = parser.handleCommand (R"({"cmd":"getScanStatus"})");
    REQUIRE (status.contains ("\"blacklisted\":1"));
}
