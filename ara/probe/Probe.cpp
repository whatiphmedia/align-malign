// Auto Malign ARA Probe: ARA phase 1 (see claude/plan-ara-live13.md).
// A pass-through ARA 2 effect that logs what the host does: documents, region sequences (tracks / take lanes),
// audio sources and content reading, edits, renderers, render-to-audio, editor embedding, archiving, and
// whether a plain (non-ARA) instance shares the process with the ARA document controllers.
//
// Log:     Documents/Auto Malign ARA Probe/probe-log.txt     (appended, one line per event)
// Summary: Documents/Auto Malign ARA Probe/probe-summary.txt (checklist, rewritten as findings come in)

#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include <atomic>
#include <map>
#include <mutex>
#include <set>

#if JUCE_WINDOWS
extern "C" __declspec (dllimport) unsigned long __stdcall GetCurrentProcessId (void);
static unsigned long probePid() { return GetCurrentProcessId(); }
#else
 #include <unistd.h>
static unsigned long probePid() { return (unsigned long) getpid(); }
#endif

namespace probe
{
using namespace juce;

static const char* kVersion = "0.2";

static String nm (const char* s)   { return s != nullptr && *s != 0 ? String::fromUTF8 (s).quoted() : String ("(no name)"); }
static String sec (double t)       { return String (t, 3) + "s"; }
static String hexId (const void* p){ return String::toHexString ((pointer_sized_int) p).getLastCharacters (6); }

//==============================================================================
// Findings: what the probe has seen so far in this process. Written as a checklist to probe-summary.txt.
struct Findings
{
    std::atomic<int> dcCreated { 0 }, dcAlive { 0 }, maxDcAlive { 0 };
    std::atomic<int> maxSeqInDoc { 0 }, maxSourcesInDoc { 0 }, maxRegionsInSeq { 0 }, maxRegionsInDoc { 0 };
    std::atomic<int> contentReads { 0 }, contentReadFails { 0 };
    std::atomic<double> bestReadSpeed { 0.0 };   // x realtime
    std::atomic<int> regionPropChanges { 0 }, regionSeqMoves { 0 }, sourceContentChanges { 0 }, regionContentChanges { 0 };
    std::atomic<int> undoDeactivations { 0 }, tempoEntriesSeen { 0 };
    std::atomic<int> playbackRenderers { 0 }, editorRenderers { 0 }, editorViews { 0 }, editorsOpened { 0 }, selections { 0 };
    std::atomic<int> nonRealtimePrepares { 0 }, nonRealtimeBlocks { 0 };
    std::atomic<int> archiveStores { 0 }, archiveRestores { 0 };
    std::atomic<int> instancesTotal { 0 }, instancesAlive { 0 }, maxInstancesAlive { 0 }, araInstances { 0 }, plainInstances { 0 };
    std::atomic<int> plainSawDocs { 0 };
    std::atomic<int> fileReads { 0 }, fileReadFails { 0 }, noopEdits { 0 };
    std::atomic<int> rendererSecondsWithAudio { 0 }, rendererSecondsSilent { 0 }, rendererFailedBlocks { 0 }, rateMismatches { 0 };

    static void bumpMax (std::atomic<int>& m, int v) { int cur = m.load(); while (v > cur && ! m.compare_exchange_weak (cur, v)) {} }
};

static Findings& findings() { static Findings f; return f; }

//==============================================================================
class Log
{
public:
    static Log& get() { static Log l; return l; }

    static File dir() { return File::getSpecialLocation (File::userDocumentsDirectory).getChildFile ("Auto Malign ARA Probe"); }

    void line (const String& msg)
    {
        const ScopedLock sl (lock);
        const auto now = Time::getCurrentTime();
        const auto stamp = now.formatted ("%H:%M:%S") + "." + String (now.getMilliseconds()).paddedLeft ('0', 3);
        StringArray lines;
        lines.addLines (msg);
        for (int i = 0; i < lines.size(); ++i)
        {
            const auto l = (i == 0 ? stamp + "  " : String::repeatedString (" ", 14)) + lines[i];
            if (out != nullptr) out->writeText (l + "\n", false, false, "\r\n");
            recent.add (l);
        }
        if (out != nullptr) out->flush();
        if (recent.size() > 600) recent.removeRange (0, recent.size() - 500);
        ++version;
    }

    String tail (int maxLines)
    {
        const ScopedLock sl (lock);
        const int start = jmax (0, recent.size() - maxLines);
        StringArray t;
        for (int i = start; i < recent.size(); ++i) t.add (recent[i]);
        return t.joinIntoString ("\n");
    }

    std::atomic<int> version { 0 };

    void writeSummary();

private:
    Log()
    {
        dir().createDirectory();
        auto f = dir().getChildFile ("probe-log.txt");
        out = std::make_unique<FileOutputStream> (f);   // appends
        if (out->failedToOpen()) out.reset();
        line ("");
        line ("==== Auto Malign ARA Probe " + String (kVersion) + " | process " + String ((int64) probePid())
              + " | host: " + String (PluginHostType().getHostDescription())
              + " | exe: " + File::getSpecialLocation (File::hostApplicationPath).getFullPathName()
              + " | " + SystemStats::getOperatingSystemName());
    }

    CriticalSection lock;
    std::unique_ptr<FileOutputStream> out;
    StringArray recent;
};

static void log (const String& s) { Log::get().line (s); }

//==============================================================================
// Process-wide registry of live document controllers, so any instance (ARA or plain) can see them.
struct DocInfo { int id = 0; String summary, snapshot; };

struct Registry
{
    std::mutex m;
    std::map<const void*, DocInfo> docs;
    std::atomic<int> nextDc { 1 }, nextInst { 1 }, nextRenderer { 1 };

    String describe()
    {
        std::lock_guard<std::mutex> g (m);
        if (docs.empty()) return "no ARA documents in this process";
        StringArray s;
        for (auto& [k, d] : docs) s.add ("DC#" + String (d.id) + ": " + d.summary);
        return String ((int) docs.size()) + " ARA document(s) in this process: " + s.joinIntoString ("; ");
    }
    int count() { std::lock_guard<std::mutex> g (m); return (int) docs.size(); }
    String firstSnapshot() { std::lock_guard<std::mutex> g (m); return docs.empty() ? String() : docs.begin()->second.snapshot; }
};

static Registry& registry() { static Registry r; return r; }

void Log::writeSummary()
{
    auto& f = findings();
    auto item = [] (bool ok, const String& what, const String& detail)
    { return String (ok ? "[x] " : "[ ] ") + what + (detail.isNotEmpty() ? "  -- " + detail : String()); };

    StringArray s;
    s.add ("Auto Malign ARA Probe " + String (kVersion) + " summary, " + Time::getCurrentTime().toString (true, true, true, true));
    s.add ("process " + String ((int64) probePid()) + ", host: " + String (PluginHostType().getHostDescription()));
    s.add ("");
    s.add (item (f.dcCreated > 0, "ARA document controller created", String (f.dcCreated.load()) + " created, max " + String (f.maxDcAlive.load()) + " alive at once"));
    s.add (item (f.maxSeqInDoc >= 2, "one document across several tracks", "max region sequences in one document: " + String (f.maxSeqInDoc.load())
                 + ", max regions in one document: " + String (f.maxRegionsInDoc.load()) + ", max audio sources: " + String (f.maxSourcesInDoc.load())));
    s.add (item (f.contentReads > 0, "content readers (audio samples readable)", String (f.contentReads.load()) + " sources read, "
                 + String (f.contentReadFails.load()) + " failed, best speed " + String (f.bestReadSpeed.load(), 0) + "x realtime"));
    s.add (item (f.fileReads > 0, "fallback: read the clip file from the persistent ID path", String (f.fileReads.load()) + " read, " + String (f.fileReadFails.load()) + " failed"));
    s.add (item (f.rendererSecondsWithAudio > 0, "playback renderer outputs audio while playing",
                 String (f.rendererSecondsWithAudio.load()) + " renderer-seconds with audio, " + String (f.rendererSecondsSilent.load()) + " silent, "
                 + String (f.rendererFailedBlocks.load()) + " blocks with failed reads, " + String (f.rateMismatches.load()) + " sources at another sample rate (not resampled)"));
    s.add (item (f.regionPropChanges > 0 || f.sourceContentChanges > 0, "edit notifications",
                 String (f.regionPropChanges.load()) + " region changes (" + String (f.regionSeqMoves.load()) + " moved to another track/lane), "
                 + String (f.sourceContentChanges.load()) + " source content, " + String (f.regionContentChanges.load()) + " region content, "
                 + String (f.undoDeactivations.load()) + " undo deactivations, " + String (f.noopEdits.load()) + " no-change updates (not logged)"));
    s.add (item (f.maxRegionsInSeq >= 2, "take lanes / several clips per sequence", "max regions in one sequence: " + String (f.maxRegionsInSeq.load())
                 + " (check the snapshots in the log for how lanes appear)"));
    s.add (item (f.tempoEntriesSeen > 0, "musical context (tempo map) readable", String (f.tempoEntriesSeen.load()) + " tempo entries seen"));
    s.add (item (f.playbackRenderers > 0, "playback renderer", String (f.playbackRenderers.load()) + " created"));
    s.add (item (f.nonRealtimePrepares > 0 || f.nonRealtimeBlocks > 0, "render-to-audio / offline rendering",
                 String (f.nonRealtimePrepares.load()) + " offline prepares, " + String (f.nonRealtimeBlocks.load()) + " offline blocks"));
    s.add (item (f.editorsOpened > 0 && f.editorViews > 0, "editor embedding", String (f.editorRenderers.load()) + " editor renderers, "
                 + String (f.editorViews.load()) + " editor views, " + String (f.editorsOpened.load()) + " editors opened, "
                 + String (f.selections.load()) + " selection notifications"));
    s.add (item (f.maxInstancesAlive >= 2, "multiple instances", String (f.instancesTotal.load()) + " instances total, max "
                 + String (f.maxInstancesAlive.load()) + " alive, " + String (f.araInstances.load()) + " bound to ARA, "
                 + String (f.plainInstances.load()) + " plain"));
    s.add (item (f.plainSawDocs > 0, "a plain (master) instance shares the process with the ARA documents",
                 f.plainInstances > 0 ? (f.plainSawDocs > 0 ? "yes" : "plain instance seen, but no ARA document visible to it yet")
                                      : "no plain instance yet (put the probe on the master track as a normal effect)"));
    s.add (item (f.archiveStores > 0, "state saved in the set (archive)", String (f.archiveStores.load()) + " stores, " + String (f.archiveRestores.load()) + " restores"));
    s.add ("[?] second ARA plugin (e.g. Melodyne): manual check; see the log around your MARK lines");
    s.add ("");
    s.add (registry().describe());

    dir().getChildFile ("probe-summary.txt").replaceWithText (s.joinIntoString ("\n") + "\n");
}

//==============================================================================
static String describeSource (const ARAAudioSource* s)
{
    return nm (s->getName()) + " " + String (s->getSampleRate(), 0) + " Hz " + String (s->getChannelCount()) + " ch "
         + sec ((double) s->getSampleCount() / jmax (1.0, s->getSampleRate()))
         + " id=" + String (s->getPersistentID()).quoted() + (s->isSampleAccessEnabled() ? " access=on" : " access=off");
}

static String describeRegion (const ARAPlaybackRegion* r)
{
    auto* mod = r->getAudioModification();
    return "region " + nm (r->getName()) + " play " + sec (r->getStartInPlaybackTime()) + "-" + sec (r->getEndInPlaybackTime())
         + " from source " + sec (r->getStartInAudioModificationTime())
         + " | mod " + nm (mod->getName()) + " | src " + nm (mod->getAudioSource()->getName())
         + (r->isTimestretchEnabled() ? " | stretch" : "");
}

static String colourOf (const ARA::ARAColor* c)
{
    return c == nullptr ? String ("-") : Colour::fromFloatRGBA (c->r, c->g, c->b, 1.0f).toDisplayString (false);
}

//==============================================================================
// Reads a whole audio source on a worker thread: proves content reading works and how fast it is.
class ReadJob final : public ThreadPoolJob
{
public:
    ReadJob (int dcIdIn, ARAAudioSource* s, std::shared_ptr<ARAAudioSourceReader> r)
        : ThreadPoolJob ("AM probe read"), dcId (dcIdIn), name (nm (s->getName())), araReader (std::move (r)),
          path (pathFromPersistentId (s->getPersistentID())) {}

    // Live 13's persistent ID is base64 of the file path (+ NUL).
    static String pathFromPersistentId (const std::string& id)
    {
        if (id.empty()) return {};
        MemoryOutputStream out;
        if (! Base64::convertFromBase64 (out, id.c_str())) return {};
        return String::fromUTF8 ((const char*) out.getData(), (int) strnlen ((const char*) out.getData(), out.getDataSize()));
    }

    JobStatus runJob() override
    {
        if (readAll (*araReader, "ARA (reader made on the message thread)", false))
            return jobHasFinished;

        // Fallback: the file itself
        if (path.isEmpty()) { log ("DC#" + String (dcId) + " FILE fallback " + name + ": persistent ID is not a path"); return jobHasFinished; }
        const File file (path);
        if (! file.existsAsFile()) { ++findings().fileReadFails; log ("DC#" + String (dcId) + " FILE fallback " + name + ": not found: " + path); return jobHasFinished; }
        AudioFormatManager fm;
        fm.registerBasicFormats();
        std::unique_ptr<AudioFormatReader> fr (fm.createReaderFor (file));
        if (fr == nullptr) { ++findings().fileReadFails; log ("DC#" + String (dcId) + " FILE fallback " + name + ": no reader for " + file.getFileExtension()); return jobHasFinished; }
        readAll (*fr, "FILE " + path, true);
        return jobHasFinished;
    }

private:
    bool readAll (AudioFormatReader& reader, const String& how, bool isFile)
    {

        const auto total = jmin ((int64) reader.lengthInSamples, (int64) (reader.sampleRate * 1200.0));
        const int chunk = 1 << 16;
        const int ch = (int) jmax (1u, jmin (2u, (unsigned) reader.numChannels));
        AudioBuffer<float> buf (ch, chunk);
        float peak = 0.0f;
        double sumSq = 0.0;
        int64 firstNonZero = -1;
        const auto t0 = Time::getMillisecondCounterHiRes();

        for (int64 pos = 0; pos < total; pos += chunk)
        {
            if (shouldExit()) { fail (how, "cancelled", isFile); return true; }
            const int n = (int) jmin ((int64) chunk, total - pos);
            if (! reader.read (&buf, 0, n, pos, true, true)) { fail (how, "read failed at sample " + String (pos), isFile); return false; }
            for (int c = 0; c < ch; ++c)
            {
                auto* d = buf.getReadPointer (c);
                for (int i = 0; i < n; ++i)
                {
                    const float a = std::abs (d[i]);
                    if (a > peak) peak = a;
                    sumSq += (double) d[i] * d[i];
                    if (firstNonZero < 0 && a > 1.0e-6f) firstNonZero = pos + i;
                }
            }
        }

        const auto ms = Time::getMillisecondCounterHiRes() - t0;
        const auto seconds = (double) total / jmax (1.0, reader.sampleRate);
        const auto speed = seconds / jmax (0.001, ms / 1000.0);
        const auto rms = std::sqrt (sumSq / jmax (1.0, (double) total * ch));

        auto& f = findings();
        ++(isFile ? f.fileReads : f.contentReads);
        double cur = f.bestReadSpeed.load();
        while (speed > cur && ! f.bestReadSpeed.compare_exchange_weak (cur, speed)) {}

        log ("DC#" + String (dcId) + " READ OK via " + how + " " + name + ": " + String (total) + " samples x " + String (ch) + " ch (" + sec (seconds) + ") in "
             + String (ms, 0) + " ms = " + String (speed, 0) + "x realtime | peak " + String (Decibels::gainToDecibels (peak), 1)
             + " dBFS, rms " + String (Decibels::gainToDecibels ((float) rms), 1) + " dBFS, first sound at "
             + (firstNonZero < 0 ? String ("(silent)") : sec ((double) firstNonZero / reader.sampleRate)));
        MessageManager::callAsync ([] { Log::get().writeSummary(); });
        return true;
    }

    void fail (const String& how, const String& why, bool isFile)
    {
        ++(isFile ? findings().fileReadFails : findings().contentReadFails);
        log ("DC#" + String (dcId) + " READ FAILED via " + how + " " + name + ": " + why);
    }

    int dcId;
    String name;
    std::shared_ptr<ARAAudioSourceReader> araReader;
    String path;
};

//==============================================================================
class ProbeRenderer;
struct RendererList { std::mutex m; std::set<ProbeRenderer*> all; };

struct SharedTimeSliceThread final : public TimeSliceThread
{
    SharedTimeSliceThread() : TimeSliceThread ("AM probe read-ahead") { startThread (Thread::Priority::high); }
};

// Pass-through playback renderer (from JUCE's ARA demo): plays each region's source audio at its timeline position.
class ProbeRenderer final : public ARAPlaybackRenderer
{
public:
    ProbeRenderer (ARA::PlugIn::DocumentController* dc, int dcIdIn, ReadWriteLock& l, RendererList& list)
        : ARAPlaybackRenderer (dc), dcId (dcIdIn), id (registry().nextRenderer++), lockRef (l), listRef (list)
    {
        { std::lock_guard<std::mutex> g (listRef.m); listRef.all.insert (this); }
        ++findings().playbackRenderers;
        log ("DC#" + String (dcId) + " playback renderer R" + String (id) + " created");
    }

    ~ProbeRenderer() override
    {
        { std::lock_guard<std::mutex> g (listRef.m); listRef.all.erase (this); }
        log ("DC#" + String (dcId) + " playback renderer R" + String (id) + " destroyed");
    }

    // Called once a second from the document controller's timer (message thread): logs what this renderer played.
    void reportStats()
    {
        const int b = blocks.exchange (0);
        if (b == 0) return;
        const int fails = failedBlocks.exchange (0);
        const float pk = peak.exchange (0.0f);
        auto& f = findings();
        ++(pk > 1.0e-5f ? f.rendererSecondsWithAudio : f.rendererSecondsSilent);
        f.rendererFailedBlocks += fails;
        log ("DC#" + String (dcId) + " R" + String (id) + " played " + String (b) + " blocks: output peak "
             + (pk > 1.0e-5f ? String (Decibels::gainToDecibels (pk), 1) + " dBFS" : String ("SILENT"))
             + " (before Probe gain), " + String (fails) + " blocks with failed reads" + (rateMismatch.exchange (false) ? ", SOURCE SAMPLE RATE DIFFERS (not resampled)" : ""));
    }

    void prepareToPlay (double sr, int maxBlock, int numCh, AudioProcessor::ProcessingPrecision, AlwaysNonRealtime anr) override
    {
        sampleRate = sr; maxSamples = maxBlock; numChannels = numCh;
        tempBuffer = std::make_unique<AudioBuffer<float>> (numChannels, maxSamples);
        const bool offline = anr == AlwaysNonRealtime::yes;
        if (offline) ++findings().nonRealtimePrepares;
        readers.clear();

        StringArray names;
        for (auto* r : getPlaybackRegions())
        {
            names.add (nm (r->getName()));
            auto* src = r->getAudioModification()->getAudioSource();
            if (readers.count (src) != 0) continue;
            auto reader = std::make_unique<ARAAudioSourceReader> (src);
            if (offline)
                readers[src] = std::move (reader);
            else
                readers[src] = std::make_unique<BufferingAudioReader> (reader.release(), *readAhead, jmax (4 * maxBlock, roundToInt (2.0 * sr)));
        }
        log ("DC#" + String (dcId) + " R" + String (id) + " prepare " + String (sr, 0) + " Hz, block " + String (maxBlock) + ", "
             + String (numCh) + " ch, " + (offline ? "ALWAYS OFFLINE (render)" : "realtime") + ", regions: " + names.joinIntoString (", "));
        loggedMode = -1;
    }

    void releaseResources() override { readers.clear(); tempBuffer.reset(); }

    void didAddPlaybackRegion (ARA::PlugIn::PlaybackRegion* r) noexcept override
    { log ("DC#" + String (dcId) + " R" + String (id) + " + " + nm (static_cast<ARAPlaybackRegion*> (r)->getName())); }

    void willRemovePlaybackRegion (ARA::PlugIn::PlaybackRegion* r) noexcept override
    { log ("DC#" + String (dcId) + " R" + String (id) + " - " + nm (static_cast<ARAPlaybackRegion*> (r)->getName())); }

    bool processBlock (AudioBuffer<float>& buffer, AudioProcessor::Realtime realtime, const AudioPlayHead::PositionInfo& pos) noexcept override
    {
        const ScopedTryReadLock lk (lockRef);
        if (! lk.isLocked()) { buffer.clear(); return true; }

        const int mode = realtime == AudioProcessor::Realtime::no ? 1 : 0;
        if (mode == 1) ++findings().nonRealtimeBlocks;
        if (mode != loggedMode)   // logs only on a mode change (rare), so the audio thread is not flooded
        {
            loggedMode = mode;
            log ("DC#" + String (dcId) + " R" + String (id) + (mode ? " now OFFLINE (render / freeze / bounce)" : " now realtime")
                 + " at " + sec (pos.getTimeInSeconds().orFallback (0.0)) + ", playing=" + String (pos.getIsPlaying() ? "yes" : "no"));
        }

        const int numSamples = buffer.getNumSamples();
        bool ok = true, any = false;

        if (pos.getIsPlaying())
        {
            const auto t = pos.getTimeInSamples().orFallback (0);
            const auto block = Range<int64>::withStartAndLength (t, numSamples);

            for (auto* r : getPlaybackRegions())
            {
                const auto play = r->getSampleRange (sampleRate, ARAPlaybackRegion::IncludeHeadAndTail::no);
                auto range = block.getIntersectionWith (play);
                if (range.isEmpty()) continue;

                Range<int64> modRange { r->getStartInAudioModificationSamples(), r->getEndInAudioModificationSamples() };
                const auto offset = modRange.getStart() - play.getStart();
                range = range.getIntersectionWith (modRange.movedToStartAt (play.getStart()));
                if (range.isEmpty()) continue;

                auto* src = r->getAudioModification()->getAudioSource();
                auto it = readers.find (src);
                if (it == readers.end() || src->getChannelCount() != numChannels) { ok = false; continue; }
                if (std::abs (src->getSampleRate() - sampleRate) > 0.5)
                {
                    if (! rateMismatch.exchange (true)) ++findings().rateMismatches;
                    ok = false;
                    continue;
                }

                if (auto* b = dynamic_cast<BufferingAudioReader*> (it->second.get()))
                    b->setReadTimeout (mode ? 100 : 0);

                const int n = (int) range.getLength();
                const int start = (int) (range.getStart() - block.getStart());
                auto& dst = any ? *tempBuffer : buffer;
                if (! it->second->read (&dst, start, n, range.getStart() + offset, true, true)) { ok = false; continue; }

                if (any)
                    for (int c = 0; c < numChannels; ++c) buffer.addFrom (c, start, *tempBuffer, c, start, n);
                else
                {
                    if (start != 0) buffer.clear (0, start);
                    if (start + n < numSamples) buffer.clear (start + n, numSamples - (start + n));
                    any = true;
                }
            }
        }

        if (! any) buffer.clear();
        if (pos.getIsPlaying())
        {
            ++blocks;
            if (! ok) ++failedBlocks;
            const float pk = buffer.getMagnitude (0, numSamples);
            float cur = peak.load();
            while (pk > cur && ! peak.compare_exchange_weak (cur, pk)) {}
        }
        return ok;
    }

    using ARAPlaybackRenderer::processBlock;

private:
    int dcId, id;
    ReadWriteLock& lockRef;
    SharedResourcePointer<SharedTimeSliceThread> readAhead;
    std::map<ARAAudioSource*, std::unique_ptr<AudioFormatReader>> readers;
    std::unique_ptr<AudioBuffer<float>> tempBuffer;
    double sampleRate = 48000.0;
    int maxSamples = 512, numChannels = 2;
    std::atomic<int> loggedMode { -1 };
    RendererList& listRef;
    std::atomic<int> blocks { 0 }, failedBlocks { 0 };
    std::atomic<float> peak { 0.0f };
    std::atomic<bool> rateMismatch { false };
};

class ProbeEditorRenderer final : public ARAEditorRenderer
{
public:
    ProbeEditorRenderer (ARA::PlugIn::DocumentController* dc, int dcIdIn) : ARAEditorRenderer (dc), dcId (dcIdIn)
    { ++findings().editorRenderers; log ("DC#" + String (dcId) + " editor renderer created"); }
    ~ProbeEditorRenderer() override { log ("DC#" + String (dcId) + " editor renderer destroyed"); }
    void didAddPlaybackRegion (ARA::PlugIn::PlaybackRegion* r) noexcept override
    { log ("DC#" + String (dcId) + " editor renderer + region " + nm (static_cast<ARAPlaybackRegion*> (r)->getName())); }
    void didAddRegionSequence (ARA::PlugIn::RegionSequence* s) noexcept override
    { log ("DC#" + String (dcId) + " editor renderer + sequence " + nm (static_cast<ARARegionSequence*> (s)->getName())); }
private:
    int dcId;
};

class ProbeEditorView final : public ARAEditorView
{
public:
    ProbeEditorView (ARA::PlugIn::DocumentController* dc, int dcIdIn) : ARAEditorView (dc), dcId (dcIdIn)
    { ++findings().editorViews; log ("DC#" + String (dcId) + " editor view created"); }
    ~ProbeEditorView() override { log ("DC#" + String (dcId) + " editor view destroyed"); }
private:
    int dcId;
};

//==============================================================================
class ProbeDocumentController final : public ARADocumentControllerSpecialisation, private Timer
{
public:
    ProbeDocumentController (const ARA::PlugIn::PlugInEntry* entry, const ARA::ARADocumentControllerHostInstance* instance)
        : ARADocumentControllerSpecialisation (entry, instance), id (registry().nextDc++)
    {
        auto& f = findings();
        ++f.dcCreated;
        Findings::bumpMax (f.maxDcAlive, ++f.dcAlive);
        {
            std::lock_guard<std::mutex> g (registry().m);
            registry().docs[this] = DocInfo { id, "empty", {} };
        }
        log ("DC#" + String (id) + " document controller CREATED (" + String (f.dcAlive.load()) + " alive in this process)");
        MessageManager::callAsync ([this, alive = std::weak_ptr<bool> (aliveFlag)] { if (! alive.expired()) startTimer (1000); });
        MessageManager::callAsync ([] { Log::get().writeSummary(); });
    }

    ~ProbeDocumentController() override
    {
        aliveFlag.reset();
        stopTimer();
        pool.removeAllJobs (true, 5000);
        {
            std::lock_guard<std::mutex> g (registry().m);
            registry().docs.erase (this);
        }
        --findings().dcAlive;
        log ("DC#" + String (id) + " document controller DESTROYED");
        Log::get().writeSummary();
    }

    int getId() const { return id; }

protected:
    //------------------------------------------------------------------ editing cycle: snapshot after each edit
    void willBeginEditing (ARADocument*) override { processLock.enterWrite(); ++editCycle; }

    void didEndEditing (ARADocument* doc) override
    {
        processLock.exitWrite();
        snapshot (doc);
    }

    //------------------------------------------------------------------ structure
    void didAddRegionSequenceToDocument (ARADocument*, ARARegionSequence* s) override
    { log ("DC#" + String (id) + " + sequence (track/lane) " + nm (s->getName()) + " order " + String (s->getOrderIndex())); }
    void willRemoveRegionSequenceFromDocument (ARADocument*, ARARegionSequence* s) override
    { log ("DC#" + String (id) + " - sequence " + nm (s->getName())); }
    void didAddAudioSourceToDocument (ARADocument*, ARAAudioSource* s) override
    { log ("DC#" + String (id) + " + audio source " + describeSource (s)); }
    void willRemoveAudioSourceFromDocument (ARADocument*, ARAAudioSource* s) override
    { log ("DC#" + String (id) + " - audio source " + nm (s->getName())); }
    void didAddMusicalContextToDocument (ARADocument*, ARAMusicalContext* c) override
    { log ("DC#" + String (id) + " + musical context " + nm (c->getName())); }
    void didAddPlaybackRegionToRegionSequence (ARARegionSequence* s, ARAPlaybackRegion* r) override
    { log ("DC#" + String (id) + " sequence " + nm (s->getName()) + " + " + describeRegion (r)); }
    void willRemovePlaybackRegionFromRegionSequence (ARARegionSequence* s, ARAPlaybackRegion* r) override
    { log ("DC#" + String (id) + " sequence " + nm (s->getName()) + " - region " + nm (r->getName())); }
    void willDestroyDocument (ARADocument*) override { log ("DC#" + String (id) + " document destroyed"); }

    //------------------------------------------------------------------ edits
    void willUpdatePlaybackRegionProperties (ARAPlaybackRegion* r, ARA::PlugIn::PropertiesPtr<ARA::ARAPlaybackRegionProperties> p) override
    {
        auto& f = findings();
        const bool moved = p->regionSequenceRef != nullptr && r->getRegionSequence() != nullptr
            && reinterpret_cast<const void*> (p->regionSequenceRef)
               != static_cast<const void*> (static_cast<ARA::PlugIn::RegionSequence*> (r->getRegionSequence()));
        if (! moved && std::abs (p->startInPlaybackTime - r->getStartInPlaybackTime()) < 1.0e-9
            && std::abs (p->durationInPlaybackTime - r->getDurationInPlaybackTime()) < 1.0e-9
            && std::abs (p->startInModificationTime - r->getStartInAudioModificationTime()) < 1.0e-9
            && std::abs (p->durationInModificationTime - r->getDurationInAudioModificationTime()) < 1.0e-9)
        { ++f.noopEdits; return; }
        ++f.regionPropChanges;
        String msg = "DC#" + String (id) + " EDIT region " + nm (r->getName()) + ": play " + sec (r->getStartInPlaybackTime()) + "+" + sec (r->getDurationInPlaybackTime())
                   + " -> " + sec (p->startInPlaybackTime) + "+" + sec (p->durationInPlaybackTime)
                   + ", source " + sec (r->getStartInAudioModificationTime()) + "+" + sec (r->getDurationInAudioModificationTime())
                   + " -> " + sec (p->startInModificationTime) + "+" + sec (p->durationInModificationTime);
        if (moved)
        {
            ++f.regionSeqMoves;
            msg << " (MOVED to another sequence)";
        }
        log (msg);
    }

    void didUpdatePlaybackRegionContent (ARAPlaybackRegion* r, ARAContentUpdateScopes s) override
    { ++findings().regionContentChanges; log ("DC#" + String (id) + " region content changed " + nm (r->getName()) + scopes (s)); }

    void doUpdateAudioSourceContent (ARAAudioSource* src, ARAContentUpdateScopes s) override
    { ++findings().sourceContentChanges; log ("DC#" + String (id) + " SOURCE CONTENT changed " + nm (src->getName()) + scopes (s)); }

    void didUpdateAudioSourceProperties (ARAAudioSource* s) override
    { log ("DC#" + String (id) + " source properties: " + describeSource (s)); }

    void didUpdateRegionSequenceProperties (ARARegionSequence* s) override
    { log ("DC#" + String (id) + " sequence properties: " + nm (s->getName()) + " order " + String (s->getOrderIndex()) + " colour " + colourOf (s->getColor())); }

    void doUpdateMusicalContextContent (ARAMusicalContext* c, ARAContentUpdateScopes s) override
    { log ("DC#" + String (id) + " musical context content changed " + nm (c->getName()) + scopes (s)); }

    void didDeactivateAudioSourceForUndoHistory (ARAAudioSource* s, bool deactivate) override
    { ++findings().undoDeactivations; log ("DC#" + String (id) + " source " + nm (s->getName()) + (deactivate ? " deactivated (undo history)" : " reactivated")); }

    void didDeactivateAudioModificationForUndoHistory (ARAAudioModification* m, bool deactivate) override
    { ++findings().undoDeactivations; log ("DC#" + String (id) + " modification " + nm (m->getName()) + (deactivate ? " deactivated (undo history)" : " reactivated")); }

    //------------------------------------------------------------------ content reading
    void didEnableAudioSourceSamplesAccess (ARAAudioSource* s, bool enable) override
    {
        log ("DC#" + String (id) + " samples access " + String (enable ? "ON" : "off") + " for " + nm (s->getName()));
        // 0.1 created the host reader on a worker thread right inside this callback: every read failed.
        // 0.2 creates it on the message thread after the callback has returned, then reads on the worker.
        if (enable && readSources.insert (s).second)
            MessageManager::callAsync ([this, s, alive = std::weak_ptr<bool> (aliveFlag)]
            {
                if (alive.expired() || readSources.count (s) == 0 || ! s->isSampleAccessEnabled()) return;
                std::shared_ptr<ARAAudioSourceReader> reader (new ARAAudioSourceReader (s),
                    [] (ARAAudioSourceReader* r) { MessageManager::callAsync ([r] { delete r; }); });
                pool.addJob (new ReadJob (id, s, reader), true);
            });
    }

    void willDestroyAudioSource (ARAAudioSource* s) override { readSources.erase (s); }

    //------------------------------------------------------------------ renderers
    ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override { return new ProbeRenderer (getDocumentController(), id, processLock, renderers); }
    ARAEditorRenderer* doCreateEditorRenderer() noexcept override     { return new ProbeEditorRenderer (getDocumentController(), id); }
    ARAEditorView* doCreateEditorView() noexcept override             { return new ProbeEditorView (getDocumentController(), id); }

    //------------------------------------------------------------------ archive
    bool doStoreObjectsToStream (ARAOutputStream& out, const ARAStoreObjectsFilter* filter) noexcept override
    {
        ++findings().archiveStores;
        const auto& mods = filter->getAudioModificationsToStore<ARAAudioModification>();
        const String stamp = "AM probe archive v1, saved " + Time::getCurrentTime().toString (true, true) + " by DC#" + String (id);
        if (! out.writeString (stamp) || ! out.writeInt64 ((int64) mods.size())) return false;
        for (auto* m : mods)
            if (! out.writeString (m->getPersistentID())) return false;
        log ("DC#" + String (id) + " ARCHIVE store: " + String ((int) mods.size()) + " modifications");
        MessageManager::callAsync ([] { Log::get().writeSummary(); });
        return true;
    }

    bool doRestoreObjectsFromStream (ARAInputStream& in, const ARARestoreObjectsFilter* filter) noexcept override
    {
        ++findings().archiveRestores;
        const auto stamp = in.readString();
        const auto n = in.readInt64();
        int matched = 0;
        for (int64 i = 0; i < n && ! in.failed(); ++i)
            if (filter->getAudioModificationToRestoreStateWithID<ARAAudioModification> (in.readString().toRawUTF8()) != nullptr) ++matched;
        log ("DC#" + String (id) + " ARCHIVE restore: \"" + stamp + "\", " + String (n) + " stored, " + String (matched) + " matched"
             + (in.failed() ? " (stream FAILED)" : ""));
        return ! in.failed();
    }

private:
    static String scopes (ARAContentUpdateScopes s)
    {
        StringArray a;
        if (s.affectSamples())   a.add ("samples");
        if (s.affectNotes())     a.add ("notes");
        if (s.affectTimeline())  a.add ("timeline");
        if (s.affectTuning())    a.add ("tuning");
        if (s.affectHarmonies()) a.add ("harmonies");
        return " [" + a.joinIntoString (",") + "]";
    }

    void snapshot (ARADocument* doc)
    {
        auto& f = findings();
        const auto& seqs = doc->getRegionSequences();
        const auto& sources = doc->getAudioSources();
        const auto& contexts = doc->getMusicalContexts();
        int regions = 0;

        StringArray s;
        for (auto* c : contexts)
        {
            const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeTempoEntries> tempo (c);
            const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeBarSignatures> bars (c);
            const int nt = tempo ? (int) tempo.getEventCount() : -1;
            if (nt > 0) Findings::bumpMax (f.tempoEntriesSeen, nt);
            String t = "  context " + nm (c->getName()) + ": tempo entries " + (nt < 0 ? String ("n/a") : String (nt))
                     + ", bar signatures " + (bars ? String ((int) bars.getEventCount()) : String ("n/a"));
            if (nt > 0) { const auto e = tempo.getDataForEvent (0); t << ", first tempo entry " << String (e.quarterPosition, 2) << " q @ " << sec (e.timePosition); }
            s.add (t);
        }
        for (auto* q : seqs)
        {
            const auto& rs = q->getPlaybackRegions();
            regions += (int) rs.size();
            Findings::bumpMax (f.maxRegionsInSeq, (int) rs.size());
            s.add ("  sequence " + nm (q->getName()) + " order " + String (q->getOrderIndex()) + " colour " + colourOf (q->getColor())
                   + " ref " + hexId (q->getHostRef()) + ": " + String ((int) rs.size()) + " region(s)");
            for (auto* r : rs) s.add ("    " + describeRegion (r));
        }
        for (auto* src : sources) s.add ("  source " + describeSource (src));

        const String summary = String ((int) seqs.size()) + " sequences, " + String (regions) + " regions, "
                             + String ((int) sources.size()) + " sources, " + String ((int) contexts.size()) + " contexts";
        const String text = "DC#" + String (id) + " SNAPSHOT " + nm (doc->getName()) + ": " + summary + "\n" + s.joinIntoString ("\n");

        Findings::bumpMax (f.maxSeqInDoc, (int) seqs.size());
        Findings::bumpMax (f.maxSourcesInDoc, (int) sources.size());
        Findings::bumpMax (f.maxRegionsInDoc, regions);

        {
            std::lock_guard<std::mutex> g (registry().m);
            registry().docs[this] = DocInfo { id, summary, text };
        }
        if (text != lastSnapshot)
        {
            lastSnapshot = text;
            log (text);
            Log::get().writeSummary();
        }
    }

    void timerCallback() override
    {
        std::lock_guard<std::mutex> g (renderers.m);
        for (auto* r : renderers.all) r->reportStats();
    }

    const int id;
    std::shared_ptr<bool> aliveFlag = std::make_shared<bool> (true);
    RendererList renderers;
    ReadWriteLock processLock;
    ThreadPool pool { ThreadPoolOptions{}.withThreadName ("AM probe reader").withNumberOfThreads (1) };
    std::set<ARAAudioSource*> readSources;
    String lastSnapshot;
    int editCycle = 0;
};

//==============================================================================
class ProbeProcessor final : public AudioProcessor, public AudioProcessorARAExtension
{
public:
    ProbeProcessor()
        : AudioProcessor (BusesProperties().withInput ("Input", AudioChannelSet::stereo(), true)
                                           .withOutput ("Output", AudioChannelSet::stereo(), true)),
          id (registry().nextInst++)
    {
        addParameter (gain = new AudioParameterFloat (ParameterID { "probeGain", 1 }, "Probe gain", -24.0f, 6.0f, 0.0f));
        auto& f = findings();
        ++f.instancesTotal;
        Findings::bumpMax (f.maxInstancesAlive, ++f.instancesAlive);
        log ("instance #" + String (id) + " created (" + String (f.instancesAlive.load()) + " alive)");
    }

    ~ProbeProcessor() override
    {
        --findings().instancesAlive;
        log ("instance #" + String (id) + " destroyed (" + role() + ")");
    }

    String role() const
    {
        StringArray r;
        if (isPlaybackRenderer()) r.add ("ARA playback");
        if (isEditorRenderer())   r.add ("ARA editor renderer");
        if (isEditorView())       r.add ("ARA editor view");
        return r.isEmpty() ? String ("plain (not bound to ARA)") : r.joinIntoString (" + ");
    }

    bool isAra() const { return isPlaybackRenderer() || isEditorRenderer() || isEditorView(); }

    // Called on prepare and from the editor timer: records the role once, and whether a plain instance sees the ARA documents.
    void checkRole()
    {
        auto& f = findings();
        const bool ara = isAra();
        if (! roleCounted)
        {
            roleCounted = true;
            if (ara) ++f.araInstances; else ++f.plainInstances;
        }
        if (! ara && ! sawDocs && registry().count() > 0)
        {
            sawDocs = true;
            ++f.plainSawDocs;
            log ("instance #" + String (id) + " (plain) SEES the ARA documents: " + registry().describe());
            Log::get().writeSummary();
        }
    }

    void prepareToPlay (double sr, int block) override
    {
        log ("instance #" + String (id) + " prepare " + String (sr, 0) + " Hz, block " + String (block) + ", " + role()
             + (isNonRealtime() ? ", NON-REALTIME" : "") + " | " + registry().describe());
        checkRole();
        prepareToPlayForARA (sr, block, getMainBusNumOutputChannels(), getProcessingPrecision());
        Log::get().writeSummary();
    }

    void releaseResources() override { releaseResourcesForARA(); }

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto out = l.getMainOutputChannelSet();
        return (out == AudioChannelSet::mono() || out == AudioChannelSet::stereo()) && l.getMainInputChannelSet() == out;
    }

    void processBlock (AudioBuffer<float>& buffer, MidiBuffer&) override
    {
        ScopedNoDenormals nd;
        if (isPlaybackRenderer())
        {
            if (! processBlockForARA (buffer, isRealtime(), getPlayHead()))
                failedBlocks.fetch_add (1);
        }
        // plain instance: the input passes through
        buffer.applyGain (Decibels::decibelsToGain (gain->get()));
    }

    using AudioProcessor::processBlock;

    double getTailLengthSeconds() const override { double t = 0; return getTailLengthSecondsForARA (t) ? t : 0.0; }

    const String getName() const override { return "Auto Malign ARA Probe"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}

    void getStateInformation (MemoryBlock& mb) override
    {
        MemoryOutputStream (mb, false).writeFloat (gain->get());
        log ("instance #" + String (id) + " plugin state saved (" + role() + ")");
    }

    void setStateInformation (const void* d, int n) override
    {
        if (n >= 4) *gain = MemoryInputStream (d, (size_t) n, false).readFloat();
        log ("instance #" + String (id) + " plugin state restored");
    }

    bool hasEditor() const override { return true; }
    AudioProcessorEditor* createEditor() override;

    const int id;
    AudioParameterFloat* gain = nullptr;
    std::atomic<int> failedBlocks { 0 };

private:
    bool roleCounted = false, sawDocs = false;
};

//==============================================================================
class ProbeEditor final : public AudioProcessorEditor, public AudioProcessorEditorARAExtension,
                          private Timer, private ARAEditorView::Listener
{
public:
    explicit ProbeEditor (ProbeProcessor& p) : AudioProcessorEditor (&p), AudioProcessorEditorARAExtension (&p), proc (p)
    {
        ++findings().editorsOpened;
        log ("instance #" + String (p.id) + " editor OPENED (" + p.role() + (isARAEditorView() ? ", embedded ARA editor view" : "") + ")");
        if (auto* v = getARAEditorView()) v->addListener (this);

        status.setJustificationType (Justification::topLeft);
        status.setFont (FontOptions (13.0f));
        addAndMakeVisible (status);

        text.setMultiLine (true);
        text.setReadOnly (true);
        text.setScrollbarsShown (true);
        text.setFont (FontOptions (Font::getDefaultMonospacedFontName(), 12.0f, Font::plain));
        addAndMakeVisible (text);

        for (auto* b : { &mark, &openFolder, &summary }) addAndMakeVisible (*b);
        mark.onClick = [this] { log ("---------------- MARK " + String (++marks) + " (instance #" + String (proc.id) + ") ----------------"); Log::get().writeSummary(); };
        openFolder.onClick = [] { Log::dir().revealToUser(); };
        summary.onClick = [] { Log::get().writeSummary(); Log::dir().getChildFile ("probe-summary.txt").startAsProcess(); };

        setResizable (true, false);
        setSize (900, 460);
        startTimer (500);
        timerCallback();
    }

    ~ProbeEditor() override
    {
        if (auto* v = getARAEditorView()) v->removeListener (this);
        log ("instance #" + String (proc.id) + " editor closed");
    }

    void paint (Graphics& g) override { g.fillAll (Colour (0xff15171a)); }

    void resized() override
    {
        auto r = getLocalBounds().reduced (8);
        auto top = r.removeFromTop (28);
        mark.setBounds (top.removeFromLeft (110)); top.removeFromLeft (6);
        openFolder.setBounds (top.removeFromLeft (130)); top.removeFromLeft (6);
        summary.setBounds (top.removeFromLeft (130));
        r.removeFromTop (6);
        status.setBounds (r.removeFromTop (64));
        text.setBounds (r);
    }

private:
    void timerCallback() override
    {
        proc.checkRole();
        status.setText ("Auto Malign ARA Probe " + String (kVersion) + " | instance #" + String (proc.id) + " | process " + String ((int64) probePid())
                        + " | " + proc.role() + (proc.failedBlocks > 0 ? " | " + String (proc.failedBlocks.load()) + " blocks with unreadable regions" : String())
                        + "\n" + registry().describe()
                        + "\nLog: " + Log::dir().getChildFile ("probe-log.txt").getFullPathName(), dontSendNotification);

        const int v = Log::get().version.load();
        if (v != shownVersion)
        {
            shownVersion = v;
            text.setText (Log::get().tail (300), false);
            text.moveCaretToEnd();
        }
    }

    void onNewSelection (const ARAViewSelection& sel) override
    {
        ++findings().selections;
        StringArray names;
        for (auto* r : sel.getPlaybackRegions<ARAPlaybackRegion>()) names.add (nm (r->getName()));
        String range = "-";
        if (const ARA::ARAContentTimeRange* t = sel.getTimeRange()) range = sec (t->start) + "+" + sec (t->duration);
        log ("instance #" + String (proc.id) + " SELECTION: " + String ((int) sel.getPlaybackRegions().size()) + " regions ["
             + names.joinIntoString (", ") + "], " + String ((int) sel.getRegionSequences().size()) + " sequences, time " + range);
    }

    void onHideRegionSequences (const std::vector<ARARegionSequence*>& seqs) override
    { log ("instance #" + String (proc.id) + " host hides " + String ((int) seqs.size()) + " sequences"); }

    ProbeProcessor& proc;
    Label status;
    TextEditor text;
    TextButton mark { "Mark step" }, openFolder { "Open log folder" }, summary { "Show summary" };
    int shownVersion = -1, marks = 0;
};

AudioProcessorEditor* ProbeProcessor::createEditor() { return new ProbeEditor (*this); }

} // namespace probe

//==============================================================================
const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<probe::ProbeDocumentController>();
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new probe::ProbeProcessor(); }
