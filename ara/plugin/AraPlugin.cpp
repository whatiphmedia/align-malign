// Auto Malign ARA, phase 3: processing + playback (see claude/plan-ara-live13.md, claude/ara-phase2-shell.md).
//
//   ARA document controller  ->  one am::studio::Studio session
//     region sequences (Live tracks; take lanes are kept out)  ->  Studio tracks
//     playback regions                                         ->  where each source sits on the track's timeline
//   Sources are read with a host reader made on the MESSAGE THREAD after samples access is on (probe finding), on a
//   worker, with the clip file (persistent ID = base64 path) as the fallback, and resampled to the host rate.
//   Edits are debounced (300 ms after the last one), then only the changed section of the changed tracks is re-learned.
//   Learned frames are cached on disk by a hash of the track's region layout (sources' persistent IDs, rates, lengths),
//   so reopening a set does not re-learn.
//   After every sync or setting change the session is rendered (Studio host mode) into an immutable RenderSet:
//   a processed stem for each track whose audio differs from dry (doubles, pocket), the regions it was made from, and the
//   session-wide extras (effects, returns, throws). A region plays its processed stem only while it sits where it was
//   rendered (else dry, "updating"), with a 10 ms crossfade. The extras play on the plain instance on the Main track.
//   Tempo/key come from Live (ARA musical context). The settings are stored in the ARA archive (the Live set).
//   The editor is a debug view: session, tracks, and the live log (also in Documents/Auto Malign/ARA/ara-log.txt).
#include <juce_audio_processors/juce_audio_processors.h>
#include <juce_audio_formats/juce_audio_formats.h>
#include <juce_gui_basics/juce_gui_basics.h>
#include "am/ara/resample.h"
#include "am/ara/session_map.h"
#include "am/ara/live_set.h"
#include "am/ara/groups.h"
#include <future>
#include "am/studio/studio.h"
#include "am/studio/rt.h"
#include "am/audioshare.h"
#include <atomic>
#include <map>
#include <mutex>
#include <set>
#include <deque>

namespace amara
{
using namespace juce;
namespace st = am::studio;
namespace sm = am::ara;

static const char* kVersion = "0.4.0";
static constexpr int kDebounceMs = 300;

static File baseDir()  { return File::getSpecialLocation (File::userDocumentsDirectory).getChildFile ("Auto Malign"); }
static File logDir()   { auto d = baseDir().getChildFile ("ARA"); d.createDirectory(); return d; }
static File cacheDir() { auto d = baseDir().getChildFile ("ARA cache"); d.createDirectory(); return d; }
static std::string cacheFile (const std::string& key) { return cacheDir().getChildFile (String (key) + ".amlf").getFullPathName().toStdString(); }

static void initLog()
{
    static std::once_flag once;
    std::call_once (once, []
    {
        st::Log::get().setLevel (st::Log::Debug);
        st::Log::get().setFile (logDir().getChildFile ("ara-log.txt").getFullPathName().toStdString());
        AM_LOG (Info) << "---------------- Auto Malign ARA " << kVersion << " loaded, host: " << PluginHostType().getHostDescription();
    });
}

// The host's playback rate, from whichever instance (plain or ARA) was prepared last. 0 = not known yet.
static std::atomic<int> gHostRate { 0 };

// Live 13's persistent ID is base64 of the file path (+ NUL).
static String pathFromPersistentId (const std::string& id)
{
    if (id.empty()) return {};
    MemoryOutputStream out;
    if (! Base64::convertFromBase64 (out, id.c_str())) return {};
    return String::fromUTF8 ((const char*) out.getData(), (int) strnlen ((const char*) out.getData(), out.getDataSize()));
}

//==============================================================================
// The sources' audio at the session rate, shared by the learner and the playback renderers.
struct SourceStore
{
    using Ptr = std::shared_ptr<const st::Stereo>;
    std::mutex m;
    std::map<std::string, Ptr> byId;
    int rate = 0;
    std::atomic<int> version { 0 };

    int getRate() { std::lock_guard<std::mutex> g (m); return rate; }
    void reset (int newRate) { std::lock_guard<std::mutex> g (m); byId.clear(); rate = newRate; ++version; }
    bool put (const std::string& id, Ptr p, int atRate)
    {
        std::lock_guard<std::mutex> g (m);
        if (atRate != rate) return false;      // read for a rate that is no longer the session's
        byId[id] = std::move (p); ++version; return true;
    }
    void erase (const std::string& id) { std::lock_guard<std::mutex> g (m); byId.erase (id); ++version; }
    Ptr get (const std::string& id) { std::lock_guard<std::mutex> g (m); auto it = byId.find (id); return it == byId.end() ? nullptr : it->second; }
    bool has (const std::string& id) { return get (id) != nullptr; }
};

//==============================================================================
// Reads one source on a worker, resamples it to the session rate and puts it in the store.
// msRead/msResample: where the time went (the log shows both).
static SourceStore::Ptr readAll (AudioFormatReader& r, int targetRate, String& why, double& msRead, double& msResample)
{
    const auto t0 = Time::getMillisecondCounterHiRes();
    const auto total = jmin ((int64) r.lengthInSamples, (int64) (r.sampleRate * 1800.0));
    const int ch = (int) jmax (1u, jmin (2u, (unsigned) r.numChannels));
    AudioBuffer<float> buf (ch, (int) total);
    const int chunk = 1 << 16;
    for (int64 pos = 0; pos < total; pos += chunk)
    {
        const int n = (int) jmin ((int64) chunk, total - pos);
        if (! r.read (&buf, (int) pos, n, pos, true, ch > 1)) { why = "read failed at sample " + String (pos); return nullptr; }
    }
    const auto t1 = Time::getMillisecondCounterHiRes(); msRead = t1 - t0;
    auto s = std::make_shared<st::Stereo>();
    if (std::abs (r.sampleRate - targetRate) < 0.5)
    {
        s->L.assign (buf.getReadPointer (0), buf.getReadPointer (0) + total);
        s->R.assign (buf.getReadPointer (ch - 1), buf.getReadPointer (ch - 1) + total);
    }
    else
    {
        const sm::Resampler rs (r.sampleRate, targetRate);
        auto right = std::async (std::launch::async, [&] { return rs.process (buf.getReadPointer (ch - 1), (size_t) total); });   // both channels at once
        s->L = rs.process (buf.getReadPointer (0), (size_t) total);
        s->R = right.get();
    }
    msResample = Time::getMillisecondCounterHiRes() - t1;
    return s;
}

//==============================================================================
// One rendered state of the session. Immutable once published; the audio threads hold it by shared_ptr.
struct RenderSet
{
    struct Track { std::shared_ptr<const st::Stereo> stem; std::vector<sm::RegionInfo> regions; };   // stem null = dry
    int rate = 0, version = 0;
    bool bypass = false;
    std::map<const void*, Track> tracks;                 // by region sequence (ARARegionSequence*)
    std::shared_ptr<const st::Stereo> extras;            // effects, returns, throws; null = none
};
using RenderPtr = std::shared_ptr<const RenderSet>;

// Holds the current and the previous set, so a reader on the audio thread rarely drops the last reference.
struct RenderSlot
{
    SpinLock lock;
    RenderPtr cur, prev;
    std::atomic<int> version { 0 };
    void publish (RenderPtr p)
    {
        RenderPtr old;   // freed here, on the publishing thread
        { const SpinLock::ScopedLockType g (lock); old = std::move (prev); prev = std::move (cur); cur = std::move (p); }
        ++version;
    }
    bool tryGet (RenderPtr& out) { const SpinLock::ScopedTryLockType g (lock); if (! g.isLocked()) return false; out = cur; return true; }
};
static RenderSlot& fxSlot() { static RenderSlot s; return s; }   // the session FX, for the plain instance on the Main track

// Work queued or running in any document controller. An offline render (export) waits for it, bounded.
static std::atomic<int> gBusy { 0 };
static std::atomic<int> gFxPlayers { 0 };
static std::atomic<bool> gBypass { false }, gDelta { false };   // instant A/B and "changes only", read by every renderer   // plain instances set to play the session FX (should be exactly one)
static void waitForSessionOffline()
{
    if (gBusy.load() == 0) return;
    const auto t0 = Time::getMillisecondCounter();
    while (gBusy.load() > 0 && Time::getMillisecondCounter() - t0 < 20000) Thread::sleep (20);
    st::LogLine (gBusy.load() > 0 ? st::Log::Warn : st::Log::Info) << "offline render waited " << (int) (Time::getMillisecondCounter() - t0) << " ms for the session"
                                                         << (gBusy.load() > 0 ? " (gave up: parts may be dry)" : "");
}

static const void* seqPtr (const std::string& hexKey) { return (const void*) (uintptr_t) std::stoull (hexKey, nullptr, 16); }

//==============================================================================
class AmDocumentController;

struct Registry   // every document controller in this process, so a plain (track/master) instance can show the session
{
    std::mutex m;
    std::vector<AmDocumentController*> all;
    void add (AmDocumentController* d)    { std::lock_guard<std::mutex> g (m); all.push_back (d); }
    void remove (AmDocumentController* d) { std::lock_guard<std::mutex> g (m); all.erase (std::remove (all.begin(), all.end(), d), all.end()); }
    AmDocumentController* first()         { std::lock_guard<std::mutex> g (m); return all.empty() ? nullptr : all.front(); }
};
static Registry& registry() { static Registry r; return r; }

//==============================================================================
// Milestone 4.2: the set as the AutoMalign Remote Script reports it (UDP 127.0.0.1:47866, JSON "am": 2): routing,
// solo, L_up of every instance. One listener per process, alive while any instance exists. Audio threads read the
// latest set through tryGet (never waits); no packet for 3 s = "Live link not connected" (solo detection off).
static std::atomic<bool> gProcessOnSolo { false };   // Process on solo (default OFF); persisted in the groups model (archive v2, 4.3)

class LiveSetLink : private Thread
{
public:
    using Ptr = std::shared_ptr<const sm::LiveSet>;
    static LiveSetLink& get() { static LiveSetLink l; return l; }
    void retain() { const std::lock_guard<std::mutex> g (m); if (refs++ == 0) startThread(); }
    void release()
    {
        bool stop = false;
        { const std::lock_guard<std::mutex> g (m); stop = (--refs == 0); }
        if (stop) { signalThreadShouldExit(); stopThread (1500); }
    }
    bool alive() const { return Time::getMillisecondCounterHiRes() - last.load() < 3000.0; }
    std::atomic<int> version { 0 };
    bool tryGet (Ptr& out) { const SpinLock::ScopedTryLockType g (lock); if (! g.isLocked()) return false; out = cur; return true; }
    Ptr copy() { const SpinLock::ScopedLockType g (lock); return cur; }

private:
    LiveSetLink() : Thread ("Auto Malign Live set") {}
    void run() override
    {
        std::vector<char> buf (65536);
        while (! threadShouldExit())
        {
            DatagramSocket sock (false);
            if (! sock.bindToPort (47866, "127.0.0.1")) { wait (2000); continue; }   // port busy: try again later
            while (! threadShouldExit())
            {
                if (sock.waitUntilReady (true, 200) != 1) continue;
                const int n = sock.read (buf.data(), (int) buf.size() - 1, false);
                if (n > 0) parse (String::fromUTF8 (buf.data(), n));
            }
        }
    }
    void parse (const String& text)
    {
        const auto v = JSON::parse (text);
        if (! v.isObject() || (int) v["am"] != 2) return;
        auto set = std::make_shared<sm::LiveSet>();
        set->anySolo = (int) v["anySolo"]; set->version = v["v"].toString().toStdString(); set->returns = v["returns"].toString().toStdString();
        if (auto* arr = v["nodes"].getArray())
            for (auto& e : *arr)
            {
                sm::LiveNode nd;
                nd.id = e["id"].toString().toStdString(); nd.name = e["n"].toString().toStdString(); nd.kind = e["k"].toString().toStdString();
                nd.out = e["out"].toString().toStdString(); nd.parent = e["p"].isString() ? e["p"].toString().toStdString() : std::string();
                nd.idx = (int) e["idx"]; nd.solo = (int) e["solo"]; nd.es = (int) e["es"]; nd.chain = (int) e["chain"]; nd.in = (int) e["in"]; nd.nc = (int) e["nc"];
                if (auto* k = e["kids"].getArray()) for (auto& x : *k) nd.kids.push_back (x.toString().toStdString());
                if (auto* k = e["inst"].getArray()) for (auto& x : *k) nd.inst.push_back ({ (int) x["id"], (int) x["lup"], x["name"].toString().toStdString() });
                set->nodes.push_back (std::move (nd));
            }
        last = Time::getMillisecondCounterHiRes();
        const bool soloChanged = cur == nullptr || cur->anySolo != set->anySolo || soloSig (*cur) != soloSig (*set);
        Ptr old;
        { const SpinLock::ScopedLockType g (lock); old = std::move (cur); cur = std::move (set); }
        ++version;
        if (soloChanged) { auto c = copy(); AM_LOG (Info) << "Live solo: anySolo=" << c->anySolo << (c->anySolo ? " (soloed: " + String (soloSig (*c)) + ")" : String()); }
    }
    static std::string soloSig (const sm::LiveSet& s) { std::string r; for (auto& n : s.nodes) if (n.es) r += (r.empty() ? "" : ", ") + n.name; return r; }

    std::mutex m;
    int refs = 0;
    SpinLock lock;
    Ptr cur;
    std::atomic<double> last { -1.0e9 };
};

//==============================================================================
// 4.6: the L2 engine's analysis workers. One pool per process, alive while any L2 device exists (threads: half the cores,
// 1..4). Each RtNode is analysed by one thread at a time; a late worker never changes the sound (render() catches up).
class RtPool
{
public:
    static RtPool& get() { static RtPool p; return p; }
    st::RtWorkerPool* retain()
    {
        const std::lock_guard<std::mutex> g (m);
        if (refs++ == 0) pool = std::make_unique<st::RtWorkerPool> (jlimit (1, 4, SystemStats::getNumCpus() / 2));
        return pool.get();
    }
    void release() { std::unique_ptr<st::RtWorkerPool> dead; { const std::lock_guard<std::mutex> g (m); if (--refs == 0) dead = std::move (pool); } }
private:
    std::mutex m;
    int refs = 0;
    std::unique_ptr<st::RtWorkerPool> pool;
};

//==============================================================================
// Plays each region's processed stem from the RenderSet when it was rendered where the region is now; otherwise the dry
// timeline from the store (resampled), or the host reader while the store has nothing yet. 10 ms crossfades between them.
class AmRenderer final : public ARAPlaybackRenderer
{
public:
    AmRenderer (ARA::PlugIn::DocumentController* dc, SourceStore& s, ReadWriteLock& l, RenderSlot& rs) : ARAPlaybackRenderer (dc), store (s), lockRef (l), slot (rs) { LiveSetLink::get().retain(); }
    ~AmRenderer() override { LiveSetLink::get().release(); }

    void prepareToPlay (double sr, int maxBlock, int numCh, AudioProcessor::ProcessingPrecision, AlwaysNonRealtime anr) override
    {
        sampleRate = sr; numChannels = numCh;
        tempBuffer = std::make_unique<AudioBuffer<float>> (numChannels, maxBlock);
        offline = anr == AlwaysNonRealtime::yes;
        readers.clear(); data.clear(); seenVersion = -1; set.reset(); seenSet = -1;
        weights.clear(); weights.reserve (512); plan.clear(); plan.reserve (512); fadeStep = (float) (1.0 / (0.010 * sr));
        for (auto* r : getPlaybackRegions())
        {
            auto* src = r->getAudioModification()->getAudioSource();
            if (readers.count (src) != 0 || std::abs (src->getSampleRate() - sr) > 0.5) continue;   // the fallback only plays same-rate sources
            auto reader = std::make_unique<ARAAudioSourceReader> (src);
            readers[src] = offline ? std::unique_ptr<AudioFormatReader> (std::move (reader))
                                   : std::make_unique<BufferingAudioReader> (reader.release(), *readAhead, jmax (4 * maxBlock, roundToInt (2.0 * sr)));
        }
        AM_LOG (Debug) << "renderer prepared " << sr << " Hz, block " << maxBlock << ", " << numCh << " ch" << (offline ? ", offline (render)" : "")
                       << ", " << getPlaybackRegions().size() << " regions";
    }

    void releaseResources() override { readers.clear(); tempBuffer.reset(); data.clear(); set.reset(); }

    bool processBlock (AudioBuffer<float>& buffer, AudioProcessor::Realtime realtime, const AudioPlayHead::PositionInfo& pos) noexcept override
    {
        buffer.clear();
        if (realtime == AudioProcessor::Realtime::no) waitForSessionOffline();
        {
            // The ARA model may only be read outside Live's edits. While it edits (dragging a clip), keep playing the last
            // plan instead of going silent: it holds no ARA objects, only our own buffers (still referenced by data/set).
            const ScopedTryReadLock lk (lockRef);
            modelReadable = lk.isLocked();
            if (modelReadable) { refresh(); refreshSet(); refreshLive(); buildPlan(); }
        }
        if (! pos.getIsPlaying()) return true;
        const int n = buffer.getNumSamples();
        const int64 t0 = pos.getTimeInSamples().orFallback (0);
        const bool delta = gDelta.load(), bypass = gBypass.load();
        bool ok = true;
        for (auto& s : plan)
        {
            const int a = (int) jlimit<int64> (0, n, (int64) std::ceil (s.p0) - t0), b = (int) jlimit<int64> (0, n, (int64) std::ceil (s.p1) - t0);
            if (b <= a) continue;
            const st::Stereo* proc = bypass ? nullptr : s.proc;
            const float target = proc != nullptr ? 1.f : 0.f;
            float& w = *s.w;
            if (s.dry == nullptr && proc == nullptr && w == target)
            {
                if (delta) continue;
                // fallback: the host reader (same rate, no stretch); only with the model readable
                if (! modelReadable || s.reader == nullptr || std::abs (s.ratio - 1.0) > 1.0e-4) { ok = false; continue; }
                if (auto* bf = dynamic_cast<BufferingAudioReader*> (s.reader)) bf->setReadTimeout (realtime == AudioProcessor::Realtime::no ? 100 : 0);
                const int64 from = (int64) std::llround (s.s0 + ((double) (t0 + a) - s.p0));
                if (from < 0 || ! s.reader->read (tempBuffer.get(), 0, b - a, from, true, true)) { ok = false; continue; }
                for (int c = 0; c < numChannels; ++c) buffer.addFrom (c, a, *tempBuffer, c, 0, b - a);
                continue;
            }
            for (int i = a; i < b; ++i)
            {
                float dl = 0, dr = 0, l = 0, rr = 0;
                if ((w < 1.f || delta) && s.dry != nullptr)
                {
                    const auto& x = *s.dry;
                    const double sp = s.s0 + ((double) (t0 + i) - s.p0) * s.ratio;
                    if (sp >= 0 && sp < (double) x.size() - 1)
                    { const size_t k = (size_t) sp; const float f = (float) (sp - (double) k); dl = x.L[k] + f * (x.L[k + 1] - x.L[k]); dr = x.R[k] + f * (x.R[k + 1] - x.R[k]); }
                }
                if (delta)   // "changes only": processed minus dry, silent where nothing is processed
                { if (proc != nullptr && (size_t) (t0 + i) < proc->size()) { l = proc->L[(size_t) (t0 + i)] - dl; rr = proc->R[(size_t) (t0 + i)] - dr; } }
                else
                {
                    l = (1.f - w) * dl; rr = (1.f - w) * dr;
                    if (w > 0.f && proc != nullptr && (size_t) (t0 + i) < proc->size()) { l += w * proc->L[(size_t) (t0 + i)]; rr += w * proc->R[(size_t) (t0 + i)]; }
                    if (w != target) w = target > w ? jmin (target, w + fadeStep) : jmax (target, w - fadeStep);
                }
                if (numChannels == 1) buffer.addSample (0, i, 0.5f * (l + rr));
                else { buffer.addSample (0, i, l); buffer.addSample (1, i, rr); }
            }
        }
        return ok;
    }

    using ARAPlaybackRenderer::processBlock;

private:
    // Picks up newly read sources. try_lock: never waits on the audio thread. (A buffer replaced after a rate change
    // may be freed here: rare, and only then.)
    void refresh()
    {
        const int v = store.version.load();
        if (v == seenVersion || ! store.m.try_lock()) return;
        std::map<ARAAudioSource*, SourceStore::Ptr> next;
        if (std::abs (store.rate - sampleRate) < 0.5)
            for (auto* r : getPlaybackRegions())
            {
                auto* src = r->getAudioModification()->getAudioSource();
                auto it = store.byId.find (src->getPersistentID());
                if (it != store.byId.end()) next[src] = it->second;
            }
        store.m.unlock();
        data.swap (next); seenVersion = v;
    }
    void refreshSet()
    {
        const int v = slot.version.load();
        if (v == seenSet) return;
        RenderPtr p; if (! slot.tryGet (p)) return;
        set.swap (p); seenSet = v;   // p (the old set) is normally still held by the slot as `prev`
    }
    void refreshLive()
    {
        auto& link = LiveSetLink::get();
        const int v = link.version.load();
        if (v != seenLive) { LiveSetLink::Ptr p; if (link.tryGet (p)) { live.swap (p); seenLive = v; } }
        liveAlive = link.alive();
    }
    // What each region plays, rebuilt from the model whenever it can be read (see processBlock).
    struct Seg { double p0 = 0, p1 = 0, s0 = 0, ratio = 1; const st::Stereo* dry = nullptr; const st::Stereo* proc = nullptr; float* w = nullptr; AudioFormatReader* reader = nullptr; };
    void buildPlan()
    {
        plan.clear();
        const bool useSet = set != nullptr && std::abs (set->rate - sampleRate) < 0.5;
        for (auto* r : getPlaybackRegions())
        {
            if (plan.size() == plan.capacity()) break;
            auto* src = r->getAudioModification()->getAudioSource();
            Seg s;
            s.p0 = r->getStartInPlaybackTime() * sampleRate; s.p1 = s.p0 + r->getDurationInPlaybackTime() * sampleRate;
            s.s0 = r->getStartInAudioModificationTime() * sampleRate;
            s.ratio = r->getDurationInPlaybackTime() > 0 ? r->getDurationInAudioModificationTime() / r->getDurationInPlaybackTime() : 1.0;
            if (useSet)
                if (auto t = set->tracks.find ((const void*) r->getRegionSequence<ARARegionSequence>()); t != set->tracks.end() && t->second.stem != nullptr
                    && sm::renderedHere (t->second.regions, src->getPersistentID(), r->getStartInAudioModificationTime(), r->getDurationInAudioModificationTime(),
                                         r->getStartInPlaybackTime(), r->getDurationInPlaybackTime()))
                    s.proc = t->second.stem.get();
            // 4.2 solo rule: Process on solo OFF + this track soloed in Live -> dry (the weight fades over 10 ms)
            if (s.proc != nullptr && liveAlive && live != nullptr && live->anySolo)
                if (auto* q = r->getRegionSequence<ARARegionSequence>(); q != nullptr
                    && live->soloDry (q->getName() != nullptr ? std::string_view (q->getName()) : std::string_view(), (int) q->getOrderIndex(), gProcessOnSolo.load()))
                    s.proc = nullptr;
            if (auto it = data.find (src); it != data.end()) s.dry = it->second.get();
            if (auto rd = readers.find (src); rd != readers.end() && src->getChannelCount() == numChannels) s.reader = rd->second.get();
            s.w = &weightFor (r, s.proc != nullptr ? 1.f : 0.f);
            plan.push_back (s);
        }
    }

    // Each region's dry<->processed mix. New regions start at their target (no fade on the first block).
    float& weightFor (ARAPlaybackRegion* r, float target)
    {
        for (auto& e : weights) if (e.first == r) return e.second;
        if (weights.size() < weights.capacity()) { weights.emplace_back (r, target); return weights.back().second; }
        spares.push_back (target); return spares.back();
    }

    struct ReadAhead final : public TimeSliceThread { ReadAhead() : TimeSliceThread ("AM ARA read-ahead") { startThread (Thread::Priority::high); } };
    SourceStore& store;
    ReadWriteLock& lockRef;
    RenderSlot& slot;
    RenderPtr set;
    int seenSet = -1;
    LiveSetLink::Ptr live;
    int seenLive = -1;
    bool liveAlive = false;
    std::vector<std::pair<ARAPlaybackRegion*, float>> weights;
    std::vector<Seg> plan;
    bool modelReadable = false;
    float fadeStep = 0.002f;
    std::deque<float> spares;   // only past 512 regions (allocates; never in practice)
    SharedResourcePointer<ReadAhead> readAhead;
    std::map<ARAAudioSource*, std::unique_ptr<AudioFormatReader>> readers;
    std::map<ARAAudioSource*, SourceStore::Ptr> data;
    std::unique_ptr<AudioBuffer<float>> tempBuffer;
    double sampleRate = 48000.0;
    int numChannels = 2, seenVersion = -1;
    bool offline = false;
};

//==============================================================================
// 4.2 debug view of the graph: Live link status, the routing tree with L_up, and which ARA track maps to which Live
// track (and whether it plays dry for solo). Message thread. doc may be null (no clips yet), thisLink 0 = not a device.
static String liveReport (ARADocument* doc, int thisLink)
{
    auto& link = LiveSetLink::get();
    const auto set = link.copy();
    const bool on = link.alive() && set != nullptr, pos = gProcessOnSolo.load();
    String r;
    r << "Live link: " << (on ? "connected (Remote Script " + String (set->version) + ")" : String ("not connected: solo detection off (processing stays on)"))
      << "  |  Process on solo: " << (pos ? "ON" : "OFF");
    if (! on) return r + "\n";
    r << "  |  anySolo: " << set->anySolo << "  |  Main FX: " << (set->mainFxOff (pos) ? "left out (solo)" : "in") << "\n";
    if (thisLink > 0)
    {
        const sm::LiveNode* where = nullptr;
        if (auto* i = set->inst (thisLink, &where)) r << "This device: AM#" << thisLink << " on '" << String (where->name) << "' (" << String (where->id) << "), L_up " << i->lup << " samples\n";
        else r << "This device: AM#" << thisLink << " not in the Remote Script's report yet\n";
    }
    r << "-- Live routing (L_up = latency in front of each Auto Malign; returns fed by: " << String (set->returns) << ") --\n" << String (set->tree());
    if (doc != nullptr)
    {
        r << "-- ARA tracks -> Live tracks --\n";
        for (auto* q : doc->getRegionSequences<ARARegionSequence>())
        {
            const std::string raw = q->getName() != nullptr ? q->getName() : "";
            const int order = (int) q->getOrderIndex();
            const auto* t = set->sequenceTrack (raw, order);
            r << "'" << raw << "' (order " << order << ") -> " << (t != nullptr ? String (t->name) + " (" + String (t->id) + ")" : String ("not mapped"))
              << ": " << (set->soloDry (raw, order, pos) ? "DRY (solo)" : "processed") << "\n";
        }
    }
    return r;
}

//==============================================================================
class AmDocumentController final : public ARADocumentControllerSpecialisation, private Timer
{
public:
    AmDocumentController (const ARA::PlugIn::PlugInEntry* entry, const ARA::ARADocumentControllerHostInstance* instance)
        : ARADocumentControllerSpecialisation (entry, instance)
    {
        initLog();
        LiveSetLink::get().retain();
        registry().add (this);
        debounce.fn = [this] { queueSync (false); };
        studio.rolesFromTags = false;   // 4.3: the groups model owns the roles (tags are read once, for a new clip)
        AM_LOG (Info) << "ARA document controller created";
        MessageManager::callAsync ([this, alive = std::weak_ptr<bool> (aliveFlag)] { if (! alive.expired()) startTimer (1000); });
    }

    ~AmDocumentController() override
    {
        if (registry().first() == this) fxSlot().publish (nullptr);
        registry().remove (this);
        LiveSetLink::get().release();
        aliveFlag.reset();
        stopTimer(); debounce.stopTimer();
        readPool.removeAllJobs (true, 10000);
        worker.removeAllJobs (true, 60000);   // a running learn finishes its track first
        gBusy -= myBusy.exchange (0);         // jobs removed unrun never released their count (an export then waited 20 s)
        AM_LOG (Info) << "ARA document controller destroyed";
    }

    // ------------------------------------------------------------ for the editor (message thread)
    String statusText() { std::lock_guard<std::mutex> g (statusLock); return status; }
    void relearnAll() { AM_LOG (Info) << "re-learn all requested (cache ignored)"; queueSync (true); }
    // Settings from the debug view (phase 4 replaces it with the Studio UI). Applied on the learner thread, then re-rendered.
    st::ProjectState stateCopy() { std::lock_guard<std::mutex> g (statusLock); return mirror; }
    void applyPreset (const std::string& name) { queueEdit ([this, name] { studio.applyPresetNamed (name); }); }
    void setParam (const std::string& id, double v)
    {
        if (id == "delta") { gDelta = v > 0.5; AM_LOG (Info) << "listen: " << (gDelta ? "changes only" : "full"); return; }
        if (id == "bypass") { gBypass = v > 0.5; AM_LOG (Info) << "bypass " << (gBypass ? "on" : "off"); queueEdit ([this, v] { studio.set ("bypass", v); }, false); return; }
        queueEdit ([this, id, v] { studio.set (id, v); });
    }

    // ------------------------------------------------------------ groups UI (4.3), message thread
    struct GroupsView { sm::GroupsModel model; std::vector<sm::AraTrack> ara; std::vector<String> status; std::vector<int> ref; };   // ref: resolved lead (track index) per ARA track
    GroupsView groupsView (const sm::LiveSet* live)
    {
        GroupsView v; bool added = false;
        {
            std::lock_guard<std::mutex> g (statusLock);
            added = sm::syncModel (model, araTracks, live);
            v.model = model; v.ara = araTracks; v.status = clipStatus;
            for (size_t i = 0; i < araTracks.size(); ++i) v.ref.push_back (i < mirror.tracks.size() ? mirror.tracks[i].ref : -1);
        }
        if (added) queueEdit ([this] { writeGroupsFiles(); }, false);
        return v;
    }
    sm::GroupsModel modelCopy() { std::lock_guard<std::mutex> g (statusLock); return model; }   // 4.6: the L2 devices read their settings
    // An edit of the model. clips = roles / leads / groups / Correct of L1 changed: re-apply them and re-render.
    void editGroups (std::function<void (sm::GroupsModel&)> fn, bool clips)
    {
        { std::lock_guard<std::mutex> g (statusLock); fn (model); gProcessOnSolo = model.global.processOnSolo; }
        queueEdit ([this, clips] { if (clips) applyModel (true); writeGroupsFiles(); }, clips);
    }

protected:
    // ------------------------------------------------------------ model edits: snapshot the layout, debounce, sync
    void willBeginEditing (ARADocument*) override { processLock.enterWrite(); }
    void didEndEditing (ARADocument* doc) override
    {
        processLock.exitWrite();
        lastDoc = doc;
        if (readMusicalContext (doc)) queueEdit ({});   // tempo/key changed: the effects follow
        auto L = buildLayout (doc);
        if (L == lastLayout) return;
        AM_LOG (Debug) << "layout changed: " << L.sessionTracks().size() << " session tracks (" << L.tracks.size() << " sequences)";
        lastLayout = L;
        { std::lock_guard<std::mutex> g (layoutLock); pendingLayout = std::move (L); }
        kickDebounce();
    }

    void doUpdateAudioSourceContent (ARAAudioSource* s, ARAContentUpdateScopes scopes) override
    {
        if (! scopes.affectSamples()) return;
        const auto id = s->getPersistentID();
        ++contentRev[id]; store.erase (id);
        AM_LOG (Info) << "source content changed: " << s->getName() << " (re-read)";
        if (s->isSampleAccessEnabled()) requestReadSoon (s);
    }

    // ------------------------------------------------------------ reading
    void didEnableAudioSourceSamplesAccess (ARAAudioSource* s, bool enable) override
    {
        if (enable) requestReadSoon (s);
    }
    void didAddAudioSourceToDocument (ARADocument*, ARAAudioSource* s) override { knownSources.insert (s); }
    void willDestroyAudioSource (ARAAudioSource* s) override { knownSources.erase (s); progressOpen.erase (s); }

    // ------------------------------------------------------------ renderers
    ARAPlaybackRenderer* doCreatePlaybackRenderer() noexcept override { return new AmRenderer (getDocumentController(), store, processLock, slot); }

    // ------------------------------------------------------------ archive: the session settings (.amsession JSON) + groups
    // v2 (4.3) = header + settings JSON + groups model JSON (roles, leads, groups, per-node settings, Process on solo).
    // v1 = header + settings JSON: the roles come from the name tags, read once per clip.
    bool doStoreObjectsToStream (ARAOutputStream& out, const ARAStoreObjectsFilter*) noexcept override
    {
        std::string json, groups;
        { std::lock_guard<std::mutex> g (statusLock); json = st::toJson (mirror); groups = model.toJson(); }
        AM_LOG (Info) << "archive v2: stored the settings (" << (int) json.size() << " bytes) and the groups (" << (int) groups.size() << " bytes)";
        return out.writeString (kArchiveV2) && out.writeString (json) && out.writeString (groups);
    }
    bool doRestoreObjectsFromStream (ARAInputStream& in, const ARARestoreObjectsFilter*) noexcept override
    {
        const String head = in.readString();
        if (in.failed()) return false;
        const bool v2 = head == kArchiveV2;
        if (! v2 && head != kArchiveV1) { AM_LOG (Info) << "archive: " << head << " (no settings)"; return true; }
        const String json = in.readString();
        if (in.failed()) return false;
        const String groups = v2 ? in.readString() : String();
        if (in.failed()) return false;
        st::ProjectState s;
        if (! st::fromJson (json.toStdString(), s)) { AM_LOG (Warn) << "archive: settings unreadable, using defaults"; return true; }
        sm::GroupsModel m; const bool haveGroups = v2 && sm::GroupsModel::fromJson (groups.toStdString(), m); const int nClips = (int) m.clips.size();
        if (v2 && ! haveGroups) AM_LOG (Warn) << "archive v2: groups unreadable, the name tags are read again";
        {
            std::lock_guard<std::mutex> g (statusLock);
            restored = std::make_unique<st::ProjectState> (s); mirror = s; mirror.tracks.clear();
            if (haveGroups) { model = std::move (m); gProcessOnSolo = model.global.processOnSolo; }
        }
        AM_LOG (Info) << "archive " << (v2 ? "v2" : "v1 (migrated: roles from the name tags, once)") << ": settings restored"
                      << (haveGroups ? ", groups restored (" + String (nClips) + " clips)" : String());
        if (haveGroups) queueEdit ([this] { applyModel (true); writeGroupsFiles(); });
        return true;
    }

private:
    static constexpr const char* kArchiveV1 = "Auto Malign ARA archive v1";
    static constexpr const char* kArchiveV2 = "Auto Malign ARA archive v2";

    // The groups model -> the session state (worker thread). roles: also refill the auto leads and re-derive the vocal analysis.
    void applyModel (bool roles)
    {
        std::vector<std::string> keys;
        {
            std::lock_guard<std::mutex> g (statusLock);
            sm::syncModel (model, araTracks, LiveSetLink::get().copy().get());
            for (auto& t : araTracks) keys.push_back (t.key);
            if (keys.size() != studio.state.tracks.size()) return;   // the session is being rebuilt: the next sync applies it
            model.applyTo (studio.state, keys);
        }
        if (roles && studio.length() > 0 && studio.learned.size() == studio.state.tracks.size()) studio.applyRoles();
        AM_LOG (Info) << "groups applied:\n" << studio.summary();
    }
    // 4.4: the reference choices the UI offers for a node (tests check them from groups.txt instead of screenshots)
    static String choices (const sm::BuiltGraph& B, int node)
    {
        if (node < 0) return {};
        String c; for (int o : B.refChoices (node)) c << (c.isEmpty() ? "" : ", ") << String (B.g[o].name);
        return "  choices: " + (c.isEmpty() ? String ("-") : c);
    }
    // 4.4 test hook: Documents/Auto Malign/ARA/test-cmd.json {"id": n, "ops": [...]} = UI edits by name (sm::applyTestOps);
    // the result goes to test-cmd-result.json {"id": n, "fails": k, "log": "..."}. Lets the Live test runner work unattended.
    void pollTestCommands()
    {
        const auto f = logDir().getChildFile ("test-cmd.json");
        if (! f.existsAsFile()) return;
        const auto text = f.loadFileAsString().toStdString(); f.deleteFile();
        st::Json j; std::string log; int fails = 0; bool clips = false;
        if (! st::parseJson (text, j) || ! j.get ("ops")) { log = "bad test-cmd.json\n"; fails = 1; }
        else
        {
            // 4.4: only clip-level ops re-render (Process on solo / node settings don't change the L1 audio)
            bool l1 = false; for (auto& o : j.get ("ops")->a) { const auto op = o.str ("op"); l1 |= ! (op == "solo_process" || op == "node.ref" || op == "node.repair"); }
            editGroups ([&] (sm::GroupsModel& m) { fails = sm::applyTestOps (m, *j.get ("ops"), log, clips); }, l1);
        }
        AM_LOG (Info) << "test hook: " << (int) j.num ("id", 0) << ", " << fails << " failed";
        logDir().getChildFile ("test-cmd-result.json").replaceWithText ("{\"id\":" + String ((int) j.num ("id", 0)) + ",\"fails\":" + String (fails)
                                                                         + ",\"log\":\"" + String (st::jsonEscape (log)) + "\"}");
    }
    // Documents/Auto Malign/ARA/groups.json (the model) + groups.txt (what the session uses), for tests and support.
    void writeGroupsFiles()
    {
        std::string json; std::vector<sm::AraTrack> ara; sm::GroupsModel m;
        { std::lock_guard<std::mutex> g (statusLock); json = model.toJson(); ara = araTracks; m = model; }
        logDir().getChildFile ("groups.json").replaceWithText (String::fromUTF8 (json.c_str()));
        const auto live = LiveSetLink::get().copy();
        const auto B = sm::buildGraph (m, ara, LiveSetLink::get().alive() ? live.get() : nullptr);
        String t; t << "Auto Malign ARA " << kVersion << " groups (" << Time::getCurrentTime().toString (true, true) << ")\n"
                    << "Process on solo: " << (m.global.processOnSolo ? "ON" : "OFF") << ", default level " << m.global.defaultLevelMode << ", lookahead " << m.global.lookahead << "\n\nClip groups (L1)\n";
        const auto& S = studio.state;
        for (auto& r : B.l1)
        {
            t << String::repeatedString ("  ", r.depth);
            if (r.kind == "header") { t << "(no group)\n"; continue; }
            if (r.kind == "l1group") { auto* gc = m.group (r.group); t << "[group] " << (gc ? gc->name : "?") << "  level " << (gc ? gc->levelMode : 0) << "  correct " << (gc && gc->correct ? 1 : 0) << "\n"; continue; }
            auto* c = m.findClip (r.key); if (! c) continue;
            t << c->name << "  role " << sm::roleName (c->role);
            if (c->role == st::TrackState::Double)
            {
                const int ix = r.ara >= 0 && (size_t) r.ara < S.tracks.size() ? S.tracks[(size_t) r.ara].ref : -1;
                const String lead = ix >= 0 && (size_t) ix < S.tracks.size() ? String (S.tracks[(size_t) ix].name) : String ("none");
                t << "  lead " << (c->ref.empty() ? "auto -> " + lead : lead);
            }
            t << "  correct " << (c->correct ? 1 : 0) << choices (B, r.node) << "\n";
        }
        t << "\nLive routing (L2 / L3; L2 engine live since 0.4.0, L3 in 4.7)" << (B.linked ? "" : " - Live link not connected: flat list") << "\n";
        for (auto& r : B.l2)
        {
            auto* n = m.findNode (r.key);
            t << String::repeatedString ("  ", r.depth) << (r.node >= 0 ? String (B.g[r.node].name) : String()) << " [" << r.kind << "]";
            if (n) t << "  correct " << (n->correct ? 1 : 0) << "  L/R " << (n->repair ? 1 : 0) << "  level " << n->levelMode;
            if (r.node >= 0 && B.g[r.node].ref >= 0) t << "  ref " << B.g[B.g[r.node].ref].name;
            if (r.nc) t << "  NOT COMPENSATED by Live";
            if (! r.note.empty()) t << "  (" << r.note << ")";
            t << choices (B, r.node) << "\n";
        }
        logDir().getChildFile ("groups.txt").replaceWithText (t);
    }

    // Live's tempo map and key (ARA musical context) -> hostBpm/hostKey. True when they changed.
    bool readMusicalContext (ARADocument* doc)
    {
        double bpm = 0; int tonic = -1; bool minor = false, varies = false; int entries = 0, keys = 0;
        for (auto* c : doc->getMusicalContexts())
        {
            const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeTempoEntries> tempo (c);
            if (tempo && bpm <= 0)
            {
                std::vector<std::pair<double, double>> tq;
                entries = (int) tempo.getEventCount();
                for (int i = 0; i < entries; ++i) { const auto e = tempo.getDataForEvent (i); tq.push_back ({ e.timePosition, e.quarterPosition }); }
                bpm = sm::tempoFromEntries (tq, &varies);
            }
            const ARA::PlugIn::HostContentReader<ARA::kARAContentTypeKeySignatures> ks (c);
            if (ks && tonic < 0 && (keys = (int) ks.getEventCount()) > 0)
            {
                const auto k = ks.getDataForEvent (0);
                tonic = sm::pitchClassFromFifths ((int) k.root); minor = sm::minorFromIntervals ((const unsigned char*) k.intervals);
            }
        }
        const String sig = String (bpm, 3) + "|" + String (tonic) + "|" + String ((int) minor);
        if (sig == lastMusical) return false;
        lastMusical = sig;
        AM_LOG (Info) << "Live tempo: " << (bpm > 0 ? String (bpm, 2) + " BPM" : String ("none")) << " (" << entries << " tempo entries" << (varies ? ", tempo changes: using the first" : "")
                      << "), key signatures: " << keys << (tonic >= 0 ? ", key " + String (st::Key { tonic, minor, 1 }.name()) : String());
        hostBpm = bpm; hostTonic = tonic; hostMinor = minor;
        return true;
    }

    // A debounce timer: restarts on every call, fires once 300 ms after the last.
    struct Debounce final : public Timer { std::function<void()> fn; void timerCallback() override { stopTimer(); if (fn) fn(); } } debounce;

    void kickDebounce()
    {
        if (MessageManager::getInstance()->isThisTheMessageThread()) { debounce.startTimer (kDebounceMs); return; }
        MessageManager::callAsync ([this, alive = std::weak_ptr<bool> (aliveFlag)] { if (! alive.expired()) debounce.startTimer (kDebounceMs); });
    }

    sm::Layout buildLayout (ARADocument* doc)
    {
        sm::Layout L;
        for (auto* q : doc->getRegionSequences<ARARegionSequence>())
        {
            sm::TrackInfo t;
            const std::string raw = q->getName() != nullptr ? q->getName() : "";
            t.order = (int) q->getOrderIndex();
            t.name = sm::displayName (raw);
            t.lane = sm::isLane (raw, t.order);
            t.key = String::toHexString ((pointer_sized_int) q).toStdString();   // stable for the life of the sequence
            for (auto* r : q->getPlaybackRegions<ARAPlaybackRegion>())
            {
                auto* src = r->getAudioModification()->getAudioSource();
                sm::RegionInfo ri;
                ri.sourceId = src->getPersistentID();
                ri.sourceSig = std::to_string ((long long) src->getSampleCount()) + "@" + std::to_string ((int) std::lround (src->getSampleRate()));
                if (auto c = contentRev.find (ri.sourceId); c != contentRev.end()) ri.sourceSig += "#" + std::to_string (c->second);
                ri.srcStart = r->getStartInAudioModificationTime(); ri.srcDur = r->getDurationInAudioModificationTime();
                ri.playStart = r->getStartInPlaybackTime();         ri.playDur = r->getDurationInPlaybackTime();
                t.regions.push_back (ri);
            }
            std::sort (t.regions.begin(), t.regions.end(), [] (auto& a, auto& b) { return a.playStart < b.playStart; });
            L.tracks.push_back (std::move (t));
        }
        return L;
    }

    // After the samples-access callback has returned: make the host reader on the message thread, read on a worker.
    void requestReadSoon (ARAAudioSource* s)
    {
        MessageManager::callAsync ([this, s, alive = std::weak_ptr<bool> (aliveFlag)]
        {
            if (alive.expired() || knownSources.count (s) == 0 || ! s->isSampleAccessEnabled()) return;
            int rate = store.getRate();
            if (rate <= 0) { rate = gHostRate.load() > 0 ? gHostRate.load() : (int) std::lround (s->getSampleRate()); store.reset (rate); AM_LOG (Info) << "session rate " << rate << " Hz"; }
            const std::string id = s->getPersistentID(), name = s->getName() != nullptr ? s->getName() : "(no name)";
            const String path = pathFromPersistentId (id);
            const int gen = ++readGen[id];
            const int64 srcCount = (int64) s->getSampleCount(); const double srcRate = s->getSampleRate();
            ++readsPending;
            if (progressOpen.insert (s).second) s->notifyAnalysisProgressStarted();
            std::shared_ptr<ARAAudioSourceReader> reader (new ARAAudioSourceReader (s), [] (ARAAudioSourceReader* r) { MessageManager::callAsync ([r] { delete r; }); });
            readPool.addJob ([this, reader, id, name, path, rate, gen, srcCount, srcRate, alive = std::weak_ptr<bool> (aliveFlag)]
            {
                struct Done { std::weak_ptr<bool> a; std::atomic<int>& n; ~Done() { if (! a.expired()) --n; } } done { alive, readsPending };
                double msRead = 0, msRs = 0;
                AudioFormatManager fm; fm.registerBasicFormats();
                std::unique_ptr<AudioFormatReader> fr (File::isAbsolutePath (path) && File (path).existsAsFile() ? fm.createReaderFor (File (path)) : nullptr);
                // The file is much faster than the host reader, but only exact: same length and rate as the ARA source
                // (an MP3 decoder that keeps the encoder delay would shift the audio, and then the lengths differ).
                const bool fileExact = fr != nullptr && fr->lengthInSamples == srcCount && std::abs (fr->sampleRate - srcRate) < 0.5;
                String why, how = fileExact ? "file" : "ARA";
                SourceStore::Ptr p = fileExact ? readAll (*fr, rate, why, msRead, msRs) : nullptr;
                if (p == nullptr) { how = "ARA"; p = readAll (*reader, rate, why, msRead, msRs); }
                if (p == nullptr && fr != nullptr)
                {
                    AM_LOG (Warn) << "ARA read failed for " << name << " (" << why << "), using the file (length " << (int64) fr->lengthInSamples << " vs " << srcCount << ")";
                    how = "file (inexact)"; p = readAll (*fr, rate, why, msRead, msRs);
                }
                if (alive.expired()) return;
                if (p == nullptr) { AM_LOG (Error) << "cannot read " << name << ": " << why; return; }
                const double secs = (double) p->size() / rate;
                const bool kept = store.put (id, p, rate);
                AM_LOG (Info) << "read " << name << " via " << how << ": " << secs << " s, " << srcRate << " Hz"
                              << (std::abs (srcRate - rate) > 0.5 ? " -> " + String (rate) + " Hz" : String()) << " | read " << (int) msRead << " ms ("
                              << (int) (secs / jmax (0.001, msRead / 1000.0)) << "x realtime), resample " << (int) msRs << " ms"
                              << (kept ? "" : " | dropped: the session rate changed meanwhile")
                              << (how == "ARA" && fr != nullptr ? " | file length " + String ((int64) fr->lengthInSamples) + " vs " + String (srcCount) : String());
                if (kept) MessageManager::callAsync ([this, gen, id, alive] { if (! alive.expired() && readGen[id] == gen) kickDebounce(); });
            });
        });
    }

    // Once a second: follow the host rate, and close the host's analysis progress for sources read and learned.
    void timerCallback() override
    {
        const int host = gHostRate.load(), rate = store.getRate();
        if (host > 0 && rate > 0 && host != rate)
        {
            AM_LOG (Info) << "host rate " << host << " Hz differs from the session's " << rate << " Hz: reading again";
            store.reset (host);
            for (auto* s : knownSources) if (s->isSampleAccessEnabled()) requestReadSoon (s);
        }
        if (! syncBusy.load())
            for (auto it = progressOpen.begin(); it != progressOpen.end();)
            {
                if (store.has ((*it)->getPersistentID())) { (*it)->notifyAnalysisProgressCompleted(); it = progressOpen.erase (it); }
                else ++it;
            }
        // 4.2: the graph debug view; Documents/Auto Malign/ARA/live-graph.txt on every change (the test runner collects it)
        if (registry().first() == this)
        {
            pollTestCommands();
            const auto rep = liveReport (lastDoc, 0);
            if (rep != liveText)
            {
                { std::lock_guard<std::mutex> g (statusLock); liveText = rep; }
                logDir().getChildFile ("live-graph.txt").replaceWithText ("Auto Malign ARA " + String (kVersion) + "  " + Time::getCurrentTime().toString (true, true, true, true) + "\n" + rep);
            }
        }
    }
public:
    String liveTextCopy() { std::lock_guard<std::mutex> g (statusLock); return liveText; }
    ARADocument* reportDoc() const { return lastDoc; }   // message thread
private:

    // ------------------------------------------------------------ the session (worker thread only)
    void queueSync (bool force)
    {
        if (force) forceNext = true;
        if (syncQueued.exchange (true)) return;   // the queued one will see the latest layout
        syncBusy = true; busy (+1);
        worker.addJob ([this]
        {
            syncQueued = false;
            sm::Layout L; { std::lock_guard<std::mutex> g (layoutLock); L = pendingLayout; }
            sync (L, forceNext.exchange (false));
            renderAndPublish();
            syncBusy = syncQueued.load(); busy (-1);
        });
    }
    // A settings edit (or nothing: just re-render), then one render for all edits queued meanwhile.
    void queueEdit (std::function<void()> edit, bool render = true)
    {
        busy (+1);
        worker.addJob ([this, edit, render]
        {
            if (edit) edit();
            mirrorState();
            if (render && ! renderQueued.exchange (true)) worker.addJob ([this] { renderQueued = false; renderAndPublish(); busy (-1); });   // carries this job's count
            else busy (-1);
        });
    }

    // work queued or running here; gBusy is the sum over all controllers (an offline render waits for it)
    std::atomic<int> myBusy { 0 };
    void busy (int d) { myBusy += d; gBusy += d; }

    void mirrorState() { std::lock_guard<std::mutex> g (statusLock); mirror = studio.state; }

    // Renders the session (host mode) and publishes it to the renderers, and its extras to the Main track instance.
    void renderAndPublish()
    {
        studio.hostBpm = hostBpm.load(); studio.hostKeyTonic = hostTonic.load(); studio.hostKeyMinor = hostMinor.load();
        mirrorState();
        auto set = std::make_shared<RenderSet>();
        set->rate = cur.rate; set->version = ++renderVersion;
        gBypass = studio.state.bypass != 0;   // bypass is instant (renderers read gBypass); the set is always the processed one
        String info;
        if (cur.keys.empty() || studio.length() == 0) info = "processing: nothing to render yet";
        else
        {
            const auto t0 = Time::getMillisecondCounterHiRes();
            auto snap = studio.state; snap.bypass = 0;
            auto R = studio.render (snap, st::RenderOptions { true });
            int processed = 0;
            for (size_t i = 0; i < cur.keys.size() && i < R.stems.size(); ++i)
            {
                RenderSet::Track tr; tr.regions = cur.tracks[i].regions;
                if (R.stems[i].size() > 0 && cur.ready[i]) { tr.stem = std::make_shared<const st::Stereo> (std::move (R.stems[i])); ++processed; }
                set->tracks[seqPtr (cur.keys[i])] = std::move (tr);
            }
            const bool fx = R.extras.size() > 0 && R.extras.peak() > 1.0e-6f;
            if (fx) set->extras = std::make_shared<const st::Stereo> (std::move (R.extras));
            const int ms = (int) (Time::getMillisecondCounterHiRes() - t0);
            info << "processing: " << String (processed) + " processed track(s), the rest dry" << "  |  session FX "
                 << (fx ? (gFxPlayers.load() == 1 ? "on the Main track device" : gFxPlayers.load() == 0 ? "NOT PLAYING: enable 'Play session FX' on the Main track device"
                                                                                                       : "playing on " + String (gFxPlayers.load()) + " devices: enable only one")
                        : String ("none")) << "  |  tempo " << String (studio.bpm(), 1) << " BPM" << (studio.hostBpm > 0 ? " (Live)" : " (detected)") << "  |  render " << ms << " ms";
            AM_LOG (Info) << "render v" << set->version << ": " << processed << " processed tracks, FX " << (fx ? "yes" : "no") << ", " << ms << " ms";
        }
        { std::lock_guard<std::mutex> g (statusLock); renderInfo = info; status = header() + "  |  " + progress + "\n" + renderInfo + "\n" + table; }
        RenderPtr p = set;
        slot.publish (p);
        if (registry().first() == this) fxSlot().publish (std::move (p));
    }

    struct Cur { int rate = 0; size_t length = 0; std::vector<std::string> keys, cacheKeys, how; std::vector<bool> ready; std::vector<sm::TrackInfo> tracks; };

    void sync (const sm::Layout& L, bool force)
    {
        const int rate = store.getRate();
        const auto tracks = L.sessionTracks();
        if (tracks.empty()) cur = Cur {};   // nothing left (also on close): no render
        if (rate <= 0 || tracks.empty()) { publish (L, rate <= 0 ? "waiting for audio" : "no clips with Auto Malign"); return; }
        const size_t len = L.length (rate);
        const auto t0 = Time::getMillisecondCounterHiRes();

        std::map<std::string, SourceStore::Ptr> srcs;
        for (auto* t : tracks) for (auto& r : t->regions) if (! srcs.count (r.sourceId)) srcs[r.sourceId] = store.get (r.sourceId);
        auto lookup = [&] (const std::string& id) -> const st::Stereo* { auto it = srcs.find (id); return it == srcs.end() ? nullptr : it->second.get(); };

        Cur nx; nx.rate = rate; nx.length = len;
        for (auto* t : tracks)
        {
            nx.keys.push_back (t->key); nx.cacheKeys.push_back (sm::cacheKey (*t, rate)); nx.tracks.push_back (*t);
            bool ready = true; for (auto& r : t->regions) ready &= srcs[r.sourceId] != nullptr;
            nx.ready.push_back (ready);
        }
        nx.how.assign (tracks.size(), "unchanged");
        // Learning silence and then re-learning each track as its audio arrives costs double: wait for the reads.
        const int ready = (int) std::count (nx.ready.begin(), nx.ready.end(), true);
        if (ready < (int) tracks.size() && readsPending.load() > 0 && ! force)
        { publish (L, "reading audio: " + String (ready) + "/" + String ((int) tracks.size()) + " tracks ready"); return; }
        const bool structural = force || rate != cur.rate || len != cur.length || nx.keys != cur.keys;

        if (structural)
        {
            std::vector<st::Stereo> audio; std::vector<st::TrackState> states;
            int stretched = 0;
            for (size_t i = 0; i < tracks.size(); ++i)
            {
                audio.push_back (sm::assemble (*tracks[i], lookup, rate, len, nullptr, &stretched));
                st::TrackState ts;
                const auto old = std::find (cur.keys.begin(), cur.keys.end(), tracks[i]->key);
                if (old != cur.keys.end() && (size_t) (old - cur.keys.begin()) < studio.state.tracks.size()) ts = studio.state.tracks[(size_t) (old - cur.keys.begin())];
                else ts.role = st::Studio::roleFromName (tracks[i]->name);   // replaced by the groups model (applyModel)
                ts.ref = -1;   // indices changed: the groups model sets the leads again (applyModel)
                ts.name = tracks[i]->name; ts.path = tracks[i]->regions.front().sourceId;
                states.push_back (ts);
            }
            if (stretched) AM_LOG (Warn) << stretched << " stretched/warped region(s): varispeeded to fit for learning (approximate)";
            studio.setSession (std::move (audio), std::move (states), rate);
            {
                std::unique_ptr<st::ProjectState> r; { std::lock_guard<std::mutex> g (statusLock); r = std::move (restored); }
                if (r != nullptr) { auto keep = studio.state.tracks; studio.state = *r; studio.state.tracks = std::move (keep); studio.history.clear(); AM_LOG (Info) << "settings from the Live set applied"; }
            }
            {   // 4.3: the clips' identities for the groups model (the audio source's persistent ID survives reopening)
                std::vector<sm::AraTrack> ara;
                for (auto* t : tracks) ara.push_back ({ sm::GroupsModel::clipKey (t->regions.front().sourceId), t->name, t->name, t->order });
                std::lock_guard<std::mutex> g (statusLock); araTracks = std::move (ara);
            }
            applyModel (false);   // roles, leads, groups before learning (learnMissing fills the auto leads)
            std::vector<bool> hit (tracks.size(), false);
            for (size_t i = 0; i < tracks.size(); ++i)
            {
                if (force || ! nx.ready[i]) { nx.how[i] = nx.ready[i] ? "learned" : "learned (waiting for audio)"; continue; }
                st::TrackLearn f;
                if (sm::loadFrames (cacheFile (nx.cacheKeys[i]), f) && f.sr == rate && sm::fitFrames (f, len))
                { studio.learned[i] = std::move (f); hit[i] = true; nx.how[i] = "cache"; }
                else nx.how[i] = "learned";
            }
            if (force) for (auto& k : cur.cacheKeys) std::remove (cacheFile (k).c_str());
            setProgress ("learning");
            studio.learnMissing ([this] (size_t d, size_t n) { setProgress ("learning " + String ((int) d) + "/" + String ((int) n)); });
            for (size_t i = 0; i < tracks.size(); ++i)
                if (nx.ready[i] && ! hit[i]) sm::saveFrames (cacheFile (nx.cacheKeys[i]), studio.learned[i]);
        }
        else
        {
            for (size_t i = 0; i < tracks.size(); ++i)
            {
                if (nx.cacheKeys[i] == cur.cacheKeys[i] && nx.ready[i] == cur.ready[i]) { nx.how[i] = cur.how[i]; studio.state.tracks[i].name = tracks[i]->name; continue; }
                studio.replaceTrackAudio (i, sm::assemble (*tracks[i], lookup, rate, len));
                studio.state.tracks[i].name = tracks[i]->name;
                st::Range r = (nx.ready[i] && cur.ready[i]) ? sm::changedRange (cur.tracks[i], *tracks[i], rate) : st::Range { 0, len };
                if (r.len() > 0)
                {
                    setProgress ("re-learning " + String (tracks[i]->name));
                    studio.relearnSection (r, (int) i);
                    nx.how[i] = r.len() == len ? "re-learned" : "re-learned " + String (r.a / (double) rate, 1).toStdString() + "-" + String (r.b / (double) rate, 1).toStdString() + " s";
                }
                if (nx.ready[i]) sm::saveFrames (cacheFile (nx.cacheKeys[i]), studio.learned[i]);
            }
        }
        cur = std::move (nx);
        publish (L, structural ? (force ? "re-learned all" : "rebuilt") : "updated", Time::getMillisecondCounterHiRes() - t0);
        // 4.4: a renamed track is not structural (same audio), but groups.txt must show the new name
        String namesSig; for (auto* t : tracks) namesSig << String (t->name) << "|";
        if (structural || namesSig != lastNamesSig) writeGroupsFiles();
        lastNamesSig = namesSig;
    }

    void setProgress (const String& p) { std::lock_guard<std::mutex> g (statusLock); progress = p; status = header() + "  |  " + p + "\n" + renderInfo + "\n" + table; }
    String header() const { return "Auto Malign ARA " + String (kVersion) + "  |  debug view (phase 3: processing)"; }

    void publish (const sm::Layout& L, const String& what, double ms = 0)
    {
        String t;
        const size_t lanes = (size_t) std::count_if (L.tracks.begin(), L.tracks.end(), [] (auto& x) { return x.lane; });
        t << "session: " << (int) cur.keys.size() << " tracks, " << String (cur.length / (double) jmax (1, cur.rate), 0) << " s at " << cur.rate << " Hz"
          << (lanes ? ", " + String ((int) lanes) + " take lane(s) not in the session" : String())
          << "  |  tempo " << String (studio.bpm(), 1) << " BPM, key " << studio.key().name() << "\n\n";
        static const char* rn[] = { "other", "lead", "double", "beat", "return", "printed fx" };
        for (size_t i = 0; i < cur.keys.size() && i < studio.state.tracks.size() && i < studio.learned.size(); ++i)
        {
            const auto& s = studio.state.tracks[i]; const auto& l = studio.learned[i];
            String role = rn[jlimit (0, 5, s.role)];
            if (s.role == st::TrackState::Double && s.ref >= 0 && (size_t) s.ref < studio.state.tracks.size()) role << " of " << studio.state.tracks[(size_t) s.ref].name;
            t << String ((int) i + 1).paddedLeft (' ', 2) << "  " << String (s.name).paddedRight (' ', 22).substring (0, 22) << "  "
              << String ((int) cur.tracks[i].regions.size()).paddedLeft (' ', 3) << " clips  " << role.paddedRight (' ', 18) << "  "
              << String ((int) l.phrases.size()).paddedLeft (' ', 4) << " phrases " << String ((int) l.onsets.size()).paddedLeft (' ', 5) << " onsets  "
              << String ((int) std::lround (100 * l.activeShare())).paddedLeft (' ', 3) << "% active  " << cur.how[i] << "\n";
        }
        AM_LOG (Info) << "sync: " << what << " in " << (int) ms << " ms";
        std::vector<String> cs;
        for (size_t i = 0; i < cur.keys.size(); ++i)
            cs.push_back (! cur.ready[i] ? String ("waiting for audio") : i < studio.learned.size() && studio.learned[i].activeShare() <= 0 ? String ("silent") : String ("active (") + cur.how[i] + ")");
        std::lock_guard<std::mutex> g (statusLock);
        clipStatus = std::move (cs);
        table = t; progress = what + (ms > 0 ? " in " + String ((int) ms) + " ms" : String());
        status = header() + "  |  " + progress + "\n" + renderInfo + "\n" + table;
    }

    // members (the worker is declared last: destroyed first)
    std::shared_ptr<bool> aliveFlag = std::make_shared<bool> (true);
    ARADocument* lastDoc = nullptr;   // message thread
    String liveText;
    ReadWriteLock processLock;
    SourceStore store;
    std::set<ARAAudioSource*> knownSources, progressOpen;
    std::map<std::string, int> contentRev, readGen;
    sm::Layout lastLayout, pendingLayout;
    std::mutex layoutLock, statusLock;
    String status = header() + "  |  waiting for clips", progress, table, renderInfo, lastMusical;
    st::ProjectState mirror;                          // the settings, for the editor and the archive (statusLock)
    String lastNamesSig;                              // 4.4: track names at the last groups-file write
    sm::GroupsModel model;                            // 4.3: what the user dictates in the groups UI (statusLock)
    std::vector<sm::AraTrack> araTracks;              // the session tracks' identities, in session order (statusLock)
    std::vector<String> clipStatus;                   // per session track (statusLock)
    std::unique_ptr<st::ProjectState> restored;       // from the archive, applied at the next rebuild (statusLock)
    std::atomic<double> hostBpm { 0 };
    std::atomic<int> hostTonic { -1 };
    std::atomic<bool> hostMinor { false }, renderQueued { false };
    int renderVersion = 0;                            // worker thread only
    RenderSlot slot;
    std::atomic<int> readsPending { 0 };
    std::atomic<bool> syncQueued { false }, syncBusy { false }, forceNext { false };
    st::Studio studio;   // worker thread only
    Cur cur;             // worker thread only
    ThreadPool readPool { ThreadPoolOptions{}.withThreadName ("AM ARA reader").withNumberOfThreads (1) };
    ThreadPool worker { ThreadPoolOptions{}.withThreadName ("AM ARA learner").withNumberOfThreads (1) };
};

//==============================================================================
class AmProcessor final : public AudioProcessor, public AudioProcessorARAExtension
{
public:
    AmProcessor() : AudioProcessor (BusesProperties().withInput ("Input", AudioChannelSet::stereo(), true).withOutput ("Output", AudioChannelSet::stereo(), true))
    {
        initLog();
        // 4.2: the Remote Script finds this device by its Link ID (as the VST3's) and reports the latency in front of it
        addParameter (linkParam = new AudioParameterFloat (ParameterID { "linkid", 1 }, "Link ID", NormalisableRange<float> (0.f, 1.f), 0.f));
        linkId = Random::getSystemRandom().nextInt (Range<int> (1, 99999));
        LiveSetLink::get().retain();
        myRing = am::AudioShare::get().publish (linkId);   // 4.6: the input by true song position, for the nodes that use this one as reference
        engineTimer.startTimerHz (4);
    }
    ~AmProcessor() override
    {
        engineTimer.stopTimer(); l2.reset();
        if (poolHeld) RtPool::get().release();
        am::AudioShare::get().withdraw (linkId);
        setFx (false); LiveSetLink::get().release();
    }
    int getLinkId() const { return linkId; }

    bool isAra() const { return isPlaybackRenderer() || isEditorRenderer() || isEditorView(); }

    // ------------------------------------------------------------ the session FX (plain instance on the Main track)
    bool sessionFx() const { return fxOn.load(); }
    void setSessionFx (bool on) { fxUserSet = true; setFx (on); AM_LOG (Info) << "session FX " << (on ? "on" : "off") << " on the device on track '" << trackName << "'"; }
    void updateTrackProperties (const TrackProperties& p) override
    {
        trackName = p.name;
        if (! fxUserSet && ! isAra() && (p.name.equalsIgnoreCase ("Main") || p.name.equalsIgnoreCase ("Master")))
        { setFx (true); AM_LOG (Info) << "session FX on: this device is on the '" << p.name << "' track"; }
    }

    void prepareToPlay (double sr, int block) override
    {
        gHostRate = (int) std::lround (sr);
        prepareToPlayForARA (sr, block, getMainBusNumOutputChannels(), getProcessingPrecision());
        // 4.6: (re)build the L2 engine for this rate and block size; processing is not running here
        hostRate = (int) std::lround (sr); maxBlock = jmax (1, block); scratch.setSize (2, maxBlock);
        L2Cfg c = cfg; if (! cfg.on && ! isAra()) c = wanted(); c.block = maxBlock; c.G = budgetFor (c);
        build (c); setLatencySamples (c.on ? c.La : 0);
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
        if (isPlaybackRenderer()) { processBlockForARA (buffer, isRealtime(), getPlayHead()); return; }
        // a plain instance (the track device, or the Main track): the input passes through, plus the session FX if enabled
        // publish the Link ID (a duplicated track copies the old value, so it is re-asserted)
        if (const float want = (float) linkId / 100000.f; std::abs (linkParam->get() - want) > 1.0e-7f) linkParam->setValueNotifyingHost (want);
        if (l2 != nullptr) processL2 (buffer);   // 4.6: the L2 node (a track / bus / return device)
        if (fxOn.load()) playFx (buffer);
    }

    // ------------------------------------------------------------ 4.6: the L2 engine, message thread
    String engineStatus() const { return status; }
    using AudioProcessor::processBlock;

    double getTailLengthSeconds() const override { double t = 0; return getTailLengthSecondsForARA (t) ? t : 0.0; }
    const String getName() const override { return "Auto Malign ARA"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const String getProgramName (int) override { return {}; }
    void changeProgramName (int, const String&) override {}
    void getStateInformation (MemoryBlock& m) override { MemoryOutputStream o (m, false); o.writeString ("amara1"); o.writeBool (fxOn.load()); o.writeBool (fxUserSet); }
    void setStateInformation (const void* d, int n) override
    {
        MemoryInputStream in (d, (size_t) n, false);
        if (in.readString() != "amara1") return;
        const bool on = in.readBool(), user = in.readBool();
        setFx (on); fxUserSet = user;
    }
    bool hasEditor() const override { return true; }
    AudioProcessorEditor* createEditor() override;

private:
    // What this device should do, from the Live link and the groups model (the Groups tab): L2 on any track / bus /
    // return device, off on Main (the L3 node: 4.7) and in ARA mode. Reference = the node picked in the Groups tab (Correct
    // on), read from that node's Auto Malign device. Changes of rate, block, lookahead, budget, reference on/off or L/R
    // repair rebuild the engine (processing suspended for that moment; Live re-compensates a new latency).
    struct L2Cfg
    {
        bool on = false, hasRef = false, repair = true;
        int La = 2048, G = 1024, block = 512, refId = 0, lupSelf = 0, lupRef = 0;
        String node, ref, note;
        bool structural (const L2Cfg& o) const { return on != o.on || La != o.La || G != o.G || block != o.block || hasRef != o.hasRef || repair != o.repair; }
    };
    static int budgetFor (const L2Cfg& c) { return jlimit (1024, 2048, c.block + jmax (0, c.lupRef - c.lupSelf) + 512); }   // the reference's lag (1 block + L_up difference) + 512 of worker time
    L2Cfg wanted()
    {
        L2Cfg c; c.block = maxBlock;
        if (isAra()) return c;
        const auto live = LiveSetLink::get().copy(); const bool linked = live != nullptr && LiveSetLink::get().alive();
        const sm::LiveNode* where = nullptr; const sm::LiveInst* me = linked ? live->inst (linkId, &where) : nullptr;
        sm::GroupsModel m; if (auto* d = registry().first()) m = d->modelCopy();
        c.La = jlimit (256, 16384, m.global.lookahead);
        if ((where != nullptr && where->kind == "main") || trackName.equalsIgnoreCase ("Main") || trackName.equalsIgnoreCase ("Master"))
        { c.note = "Main track: the L3 node comes in 4.7 (no L2 processing here)"; return c; }
        c.on = true;
        if (me == nullptr) { c.note = linked ? "not in the Live link yet: L/R repair only" : "Live link not connected: L/R repair only, no reference"; c.G = budgetFor (c); return c; }
        c.node = where->name; c.lupSelf = me->lup;
        const auto* nc = m.findNode (sm::GroupsModel::nodeKey (where->kind, where->name));
        c.repair = nc == nullptr || nc->repair;
        if (nc != nullptr && nc->correct && ! nc->ref.empty())
        {
            for (auto& n : live->nodes)
                if (sm::GroupsModel::nodeKey (n.kind, n.name) == nc->ref)
                {
                    c.ref = n.name;
                    if (n.inst.empty()) c.note = "reference '" + c.ref + "' has no Auto Malign device: alignment off";
                    else { c.hasRef = true; c.refId = n.inst.front().id; c.lupRef = n.inst.front().lup; }
                }
            if (c.ref.isEmpty()) c.note = "reference not in the Live set: alignment off";
        }
        else if (nc != nullptr && ! nc->correct) c.note = "Correct is off: L/R repair only";
        c.G = budgetFor (c);
        if (c.hasRef && c.block + jmax (0, c.lupRef - c.lupSelf) + 256 > c.G)
            c.note = "the reference arrives " + String (c.block + c.lupRef - c.lupSelf) + " samples late: more than the engine can wait for (parts are aligned to silence)";
        if (c.La < c.block) c.note << (c.note.isEmpty() ? "" : "; ") << "lookahead " << c.La << " is below the host block " << c.block << ": raise it";
        return c;
    }
    void build (const L2Cfg& c)   // processing must not be running
    {
        l2.reset(); cfg = c;
        if (! c.on || hostRate <= 0) return;
        if (! poolHeld) { pool = RtPool::get().retain(); poolHeld = true; }
        st::RtSettings s; s.lookahead = c.La; s.budget = c.G; s.repair = c.repair; s.align = c.hasRef;
        auto r = std::make_unique<st::RtStream>(); r->prepare (hostRate, s, c.hasRef, c.block, pool); l2 = std::move (r);
        refIdA = c.refId; lupSelfA = c.lupSelf; refRingNext.reset(); refSeen = -1;
        AM_LOG (Info) << "L2 engine on '" << trackName << "': lookahead " << c.La << ", budget " << c.G << ", block " << c.block << ", L/R repair " << (c.repair ? "on" : "off")
                      << (c.hasRef ? ", reference '" + c.ref + "' (AM#" + String (c.refId) + ")" : String (", no reference"));
    }
    void updateEngine()   // message thread, 4 Hz
    {
        L2Cfg c = wanted();
        if (hostRate > 0 && c.structural (cfg))
        {
            suspendProcessing (true); build (c); suspendProcessing (false);
            setLatencySamples (c.on ? c.La : 0);
        }
        else { const String n = c.note; c.G = cfg.G; cfg = c; cfg.note = n; refIdA = c.refId; lupSelfA = c.lupSelf; }
        // the reference's ring (looked up here, handed to the audio thread through a try-lock)
        if (cfg.hasRef) { auto r = am::AudioShare::get().find (cfg.refId); const SpinLock::ScopedLockType g (refLock); if (r != refRingNext) { refRingNext = std::move (r); ++refVersion; } }
        String t;
        if (! cfg.on) t << "L2 engine: off" << (cfg.note.isNotEmpty() ? " (" + cfg.note + ")" : String());
        else
        {
            t << "L2 engine: " << (cfg.node.isNotEmpty() ? "node '" + cfg.node + "' (L_up " + String (cfg.lupSelf) + ")" : String ("node unknown"))
              << ", reference " << (cfg.hasRef ? "'" + cfg.ref + "' (AM#" + String (cfg.refId) + ", L_up " + String (cfg.lupRef) + ")" : String ("none"))
              << ", L/R repair " << (cfg.repair ? "on" : "off") << "\n  lookahead " << cfg.La << " samples (" << String (cfg.La * 1000.0 / jmax (1, hostRate), 1) << " ms, reported to Live)"
              << ", worker budget " << cfg.G << ", FIR " << (l2 ? l2->node()->taps() : 0) << " taps";
            if (l2) { const auto* nd = l2->node(); const int a = nd->late.load(), b = nd->refLate.load();   // the log gets the counters when they change (at most every 2 s)
                      if ((a != loggedLate || b != loggedRefLate) && Time::getMillisecondCounter() - loggedAt > 2000) { loggedLate = a; loggedRefLate = b; loggedAt = Time::getMillisecondCounter();
                          AM_LOG (Info) << "L2 '" << trackName << "': segments analysed by the audio thread " << a << ", with a silent reference " << b << ", locates/loops " << l2->jumps; } }
            if (l2) { const auto* nd = l2->node(); t << "\n  segments the audio thread analysed itself: " << nd->late.load() << ", completed with a silent reference: " << nd->refLate.load()
                                                   << ", locates/loops: " << l2->jumps << (refGaveUp ? "  (offline render: the reference did not arrive, see the log)" : ""); }
            if (cfg.note.isNotEmpty()) t << "\n  note: " << cfg.note;
        }
        status = t;
    }
    struct RingRef final : st::RtRefSource
    {
        const am::SharedRing* r = nullptr;
        int64_t begin() const override { return r->begin(); }
        int64_t end() const override { return r->end(); }
        void read (int64_t pos, int n, float* L, float* R) const override { r->read (pos, n, L, R); }
    };
    void processL2 (AudioBuffer<float>& buffer)   // audio thread
    {
        const int n = buffer.getNumSamples(), ch = buffer.getNumChannels(); if (ch == 0 || n == 0) return;
        if (scratch.getNumSamples() < n) return;   // a block larger than announced: pass through (never seen in Live)
        float* L = buffer.getWritePointer (0); float* R = ch > 1 ? buffer.getWritePointer (1) : scratch.getWritePointer (0);
        if (ch == 1) FloatVectorOperations::copy (R, L, n);
        bool playing = false; int64 T = 0;
        if (auto* ph = getPlayHead()) if (const auto pos = ph->getPosition()) { playing = pos->getIsPlaying(); T = pos->getTimeInSamples().orFallback (0); }
        const int64 p = playing ? T - lupSelfA.load() : freePos;   // true song position (P2); stopped: free running, no reference
        freePos = p + n;
        if (playing && myRing != nullptr && p >= 0) myRing->write (L, R, n, p);   // first: a sibling may be waiting for it
        // the reference
        if (const int v = refVersion.load(); v != refSeen) { const SpinLock::ScopedTryLockType g (refLock); if (g.isLocked()) { refRing = refRingNext; refSeen = v; } }
        const st::RtRefSource* src = nullptr;
        if (playing && l2->node()->hasRef() && refRing != nullptr) { refSrc.r = refRing.get(); src = &refSrc; }
        if (src != nullptr && isNonRealtime())
        {
            if (! refGaveUp)   // offline render: wait for the reference's device to write what this block needs (export = realtime, P4)
                if (const int64 need = l2->refNeeded (p, n); need != INT64_MIN && refRing->end() < need)
                {
                    const auto t0 = Time::getMillisecondCounter();
                    while (refRing->end() < need && Time::getMillisecondCounter() - t0 < 2000) Thread::sleep (1);
                    if (refRing->end() < need) { refGaveUp = true; AM_LOG (Warn) << "offline render: the reference of '" << trackName << "' did not arrive within 2 s; aligning to silence from here"; }
                }
        }
        else if (! isNonRealtime()) refGaveUp = false;
        // solo with Process on solo OFF: this node passes through (same latency)
        bool dry = false;
        { auto& link = LiveSetLink::get();
          if (const int v = link.version.load(); v != liveSeen) { LiveSetLink::Ptr q; if (link.tryGet (q)) { live.swap (q); liveSeen = v; } }
          if (link.alive() && live != nullptr && live->anySolo && ! gProcessOnSolo.load()) { const sm::LiveNode* w = nullptr; if (live->inst (linkId, &w) != nullptr && w->es) dry = true; } }
        l2->process (p, L, R, L, R, n, src, dry);
        if (ch == 1) for (int i = 0; i < n; ++i) L[i] = 0.5f * (L[i] + R[i]);
    }
    class EngineTimer final : public Timer { public: explicit EngineTimer (AmProcessor& p) : owner (p) {} void timerCallback() override { owner.updateEngine(); } private: AmProcessor& owner; };

    std::unique_ptr<st::RtStream> l2;   // replaced only while processing is suspended (or in prepareToPlay)
    L2Cfg cfg;
    String status;
    int hostRate = 0, maxBlock = 512;
    AudioBuffer<float> scratch;
    st::RtWorkerPool* pool = nullptr; bool poolHeld = false;
    std::shared_ptr<am::SharedRing> myRing, refRing, refRingNext;
    SpinLock refLock; std::atomic<int> refVersion { 0 }; int refSeen = -1;
    std::atomic<int> refIdA { 0 }, lupSelfA { 0 };
    RingRef refSrc;
    int64 freePos = 0;
    std::atomic<bool> refGaveUp { false };
    int loggedLate = -1, loggedRefLate = -1; uint32 loggedAt = 0;
    EngineTimer engineTimer { *this };

    void setFx (bool on) { if (fxOn.exchange (on) != on) gFxPlayers += on ? 1 : -1; }
    void playFx (AudioBuffer<float>& buffer)
    {
        if (isNonRealtime()) waitForSessionOffline();
        if (const int v = fxSlot().version.load(); v != fxSeen) { RenderPtr p; if (fxSlot().tryGet (p)) { fxSet.swap (p); fxSeen = v; } }
        // 4.2 solo rule: the session FX are left out while Live has a solo and Process on solo is OFF (10 ms fade)
        auto& link = LiveSetLink::get();
        if (const int v = link.version.load(); v != liveSeen) { LiveSetLink::Ptr p; if (link.tryGet (p)) { live.swap (p); liveSeen = v; } }
        const float target = (link.alive() && live != nullptr && live->mainFxOff (gProcessOnSolo.load())) ? 0.f : 1.f;
        if (fxSet == nullptr || gBypass.load() || fxSet->extras == nullptr || std::abs (fxSet->rate - getSampleRate()) > 0.5) { fxGain = target; return; }
        auto* ph = getPlayHead(); if (ph == nullptr) return;
        const auto pos = ph->getPosition(); if (! pos || ! pos->getIsPlaying()) { fxGain = target; return; }
        const int64 t0 = pos->getTimeInSamples().orFallback (-1); if (t0 < 0) return;
        const auto& x = *fxSet->extras; const int n = buffer.getNumSamples(), ch = buffer.getNumChannels();
        const float step = (float) (1.0 / (0.010 * getSampleRate()));
        for (int i = 0; i < n; ++i)
        {
            if (fxGain != target) fxGain = target > fxGain ? jmin (target, fxGain + step) : jmax (target, fxGain - step);
            if (fxGain <= 0.f) continue;
            const size_t k = (size_t) (t0 + i); if (k >= x.size()) break;
            if (ch == 1) buffer.addSample (0, i, fxGain * 0.5f * (x.L[k] + x.R[k]));
            else { buffer.addSample (0, i, fxGain * x.L[k]); buffer.addSample (1, i, fxGain * x.R[k]); }
        }
    }
    std::atomic<bool> fxOn { false };
    bool fxUserSet = false;
    String trackName;
    RenderPtr fxSet;
    int fxSeen = -1;
    AudioParameterFloat* linkParam = nullptr;
    int linkId = 0;
    LiveSetLink::Ptr live;
    int liveSeen = -1;
    float fxGain = 1.f;
};

//==============================================================================
// Debug view: session status, the track table, and the live log.
//==============================================================================
// 4.3: the groups UI. Clip groups (L1, ARA) on top, the Live routing (L2 / L3; L2 engine since 4.6) below. Every edit goes into
// the document controller's groups model (archive v2); the rows are rebuilt from the model on the next tick.
class GroupsPanel final : public Component, private TableListBoxModel, private Timer
{
public:
    GroupsPanel()
    {
        soloProc.setTooltip ("OFF (default): a track soloed in Live plays dry and the session FX are left out. ON: processing stays.");
        soloProc.onClick = [this] { const bool v = soloProc.getToggleState(); gProcessOnSolo = v; edit ([v] (sm::GroupsModel& m) { m.global.processOnSolo = v; }, false);
                                                 AM_LOG (Info) << "Process on solo " << (v ? "ON" : "OFF"); };
        levelItems (defLevel);
        defLevel.onChange = [this] { const int v = levelOf (defLevel); edit ([v] (sm::GroupsModel& m) { m.global.defaultLevelMode = v; }, false); };
        lookahead.addItem ("Low (512)", 512); lookahead.addItem ("Balanced (2048)", 2048); lookahead.addItem ("Accurate (8192)", 8192);
        lookahead.onChange = [this] { const int v = lookahead.getSelectedId(); if (v > 0) edit ([v] (sm::GroupsModel& m) { m.global.lookahead = v; }, false); };
        newGroup.onClick = [this] { const String nm = groupName.getText().trim(); edit ([nm] (sm::GroupsModel& m) { m.addGroup (nm.isEmpty() ? "Group " + std::to_string (m.nextGroup) : nm.toStdString()); }, true); };
        renameGroup.onClick = [this] { const int g = selectedGroup(); const String nm = groupName.getText().trim(); if (g < 0 || nm.isEmpty()) return;
                                       edit ([g, nm] (sm::GroupsModel& m) { if (auto* c = m.group (g)) c->name = nm.toStdString(); }, true); };
        deleteGroup.onClick = [this] { const int g = selectedGroup(); if (g >= 0) edit ([g] (sm::GroupsModel& m) { m.removeGroup (g); }, true); };
        groupName.setTextToShowWhenEmpty ("group name", Colours::grey);
        for (auto* c : std::initializer_list<Component*> { &soloProc, &defLevelLabel, &defLevel, &lookLabel, &lookahead, &latency, &groupName, &newGroup, &renameGroup, &deleteGroup, &linkInfo, &table }) addAndMakeVisible (*c);
        defLevelLabel.setText ("Default level", dontSendNotification); lookLabel.setText ("Lookahead", dontSendNotification);
        latency.setText ("Reported latency: the lookahead, on every track / bus / return device (L2)", dontSendNotification);
        table.setModel (this); table.setRowHeight (24); table.setColour (ListBox::backgroundColourId, Colour (0xff15171a));
        auto& h = table.getHeader();
        const char* cols[] = { "Node", "Role", "Group", "Reference", "Correct", "L/R", "Level", "Status", "Note" };
        const int w[] = { 230, 130, 120, 160, 60, 45, 140, 150, 260 };
        for (int i = 0; i < 9; ++i) h.addColumn (cols[i], i + 1, w[i], 40, 600, TableHeaderComponent::notSortable);
        startTimer (400); timerCallback();
    }
    void resized() override
    {
        auto r = getLocalBounds();
        auto row = r.removeFromTop (28);
        soloProc.setBounds (row.removeFromLeft (140)); row.removeFromLeft (8);
        defLevelLabel.setBounds (row.removeFromLeft (90)); defLevel.setBounds (row.removeFromLeft (170)); row.removeFromLeft (8);
        lookLabel.setBounds (row.removeFromLeft (75)); lookahead.setBounds (row.removeFromLeft (150)); row.removeFromLeft (8);
        latency.setBounds (row);
        r.removeFromTop (6); row = r.removeFromTop (28);
        groupName.setBounds (row.removeFromLeft (180)); row.removeFromLeft (6);
        for (auto* b : { &newGroup, &renameGroup, &deleteGroup }) { b->setBounds (row.removeFromLeft (130)); row.removeFromLeft (6); }
        linkInfo.setBounds (row);
        r.removeFromTop (6); table.setBounds (r);
    }

private:
    struct Row { enum Type { Header, Group, Clip, Node } type = Header; int depth = 0; std::string key, kind; int group = -1, node = -1, ara = -1, nc = 0; String name, status, note; };

    static void levelItems (ComboBox& c) { c.addItem ("Balance as recorded", 2); c.addItem ("Own level", 1); c.addItem ("Off", 3); }
    static int levelOf (const ComboBox& c) { const int id = c.getSelectedId(); return id == 2 ? 1 : id == 1 ? 0 : -1; }
    static int levelId (int mode) { return mode == 1 ? 2 : mode == 0 ? 1 : 3; }

    void edit (std::function<void (sm::GroupsModel&)> fn, bool clips) { if (auto* d = registry().first()) d->editGroups (std::move (fn), clips); sig.clear(); }
    int selectedGroup() const { const int r = table.getSelectedRow(); return r >= 0 && r < (int) rows.size() && rows[(size_t) r].type == Row::Group ? rows[(size_t) r].group : -1; }

    void timerCallback() override
    {
        auto* d = registry().first();
        const auto live = LiveSetLink::get().copy(); const bool linked = live != nullptr && LiveSetLink::get().alive();
        if (d == nullptr) { if (! rows.empty() || sig.isEmpty()) { rows.clear(); sig = "none"; table.updateContent(); }
                            linkInfo.setText ("No clips yet: put Auto Malign ARA in the ARA slot of each clip (Clip View > ARA).", dontSendNotification); return; }
        view = d->groupsView (linked ? live.get() : nullptr);
        B = sm::buildGraph (view.model, view.ara, linked ? live.get() : nullptr);
        // what the rows show: the model, the clips' status, the resolved leads and the Live routing's structure (not its
        // solo state or the Remote Script's heartbeat: those arrive many times a second and would rebuild every control)
        String s = String (view.model.toJson()) + "|" + String ((int) linked);
        if (linked) for (auto& n : live->nodes) { s << "|" << n.id << ":" << n.name << ":" << n.kind << ":" << n.parent << ":" << n.nc; for (auto& k : n.kids) s << "," << k; }
        for (auto& x : view.status) s << "|" << x;
        for (int x : view.ref) s << "|" << x;
        linkInfo.setText (linked ? "Live link: routing from the Remote Script" : "Live link not connected: routing = a flat list of the ARA tracks", dontSendNotification);
        if (s == sig) return;
        if (auto* mc = ModalComponentManager::getInstance(); mc != nullptr && mc->getNumModalComponents() > 0) return;   // a dropdown is open: later
        sig = s; ++gen;
        soloProc.setToggleState (view.model.global.processOnSolo, dontSendNotification);
        defLevel.setSelectedId (levelId (view.model.global.defaultLevelMode), dontSendNotification);
        lookahead.setSelectedId (view.model.global.lookahead, dontSendNotification);
        rebuildRows();
        table.updateContent(); table.repaint();
    }

    void rebuildRows()
    {
        rows.clear();
        rows.push_back ({ Row::Header, 0, "", "", -1, -1, -1, 0, "Clip groups (L1, ARA clips)" });
        for (auto& r : B.l1)
        {
            Row x; x.depth = r.depth; x.key = r.key; x.kind = r.kind; x.group = r.group; x.node = r.node; x.ara = r.ara;
            if (r.kind == "header") { x.type = Row::Header; x.name = "No group"; }
            else if (r.kind == "l1group") { x.type = Row::Group; auto* g = view.model.group (r.group); x.name = g ? String (g->name) : "?";
                int n = 0; for (auto& c : view.model.clips) if (c.group == r.group) for (auto& a : view.ara) n += a.key == c.key; x.status = String (n) + " clip(s)"; }
            else { x.type = Row::Clip; x.name = r.ara >= 0 ? String (view.ara[(size_t) r.ara].name) : "?"; x.status = r.ara >= 0 && (size_t) r.ara < view.status.size() ? view.status[(size_t) r.ara] : String ("learning"); }
            rows.push_back (x);
        }
        rows.push_back ({ Row::Header, 0, "", "", -1, -1, -1, 0, "Live routing: L2 tracks / buses / returns (processed by their Auto Malign device), L3 Main (4.7)" });
        for (auto& r : B.l2)
        {
            Row x; x.type = Row::Node; x.depth = r.depth; x.key = r.key; x.kind = r.kind; x.node = r.node; x.ara = r.ara; x.nc = r.nc;
            x.name = r.node >= 0 ? String (B.g[r.node].name) + "  [" + String (r.kind) + "]" : String(); x.status = String (r.kind) == "main" ? "L3: 4.7" : "L2 device"; x.note = r.note;
            if (r.nc) x.note = "WARNING: not compensated by Live" + (x.note.isEmpty() ? String() : "; " + x.note);
            rows.push_back (x);
        }
    }

    // ------------------------------------------------------------ TableListBoxModel
    int getNumRows() override { return (int) rows.size(); }
    void paintRowBackground (Graphics& g, int row, int, int, bool selected) override
    {
        if (row < 0 || row >= (int) rows.size()) return;
        const auto& r = rows[(size_t) row];
        g.fillAll (selected ? Colour (0xff2c3b52) : r.type == Row::Header ? Colour (0xff23262b) : r.type == Row::Group ? Colour (0xff1c2129) : Colour (0xff15171a));
    }
    void paintCell (Graphics& g, int row, int col, int w, int h, bool) override
    {
        if (row < 0 || row >= (int) rows.size()) return;
        const auto& r = rows[(size_t) row];
        g.setColour (r.nc && col == 9 ? Colour (0xffffb347) : Colours::white.withAlpha (r.type == Row::Header ? 0.95f : 0.85f));
        g.setFont (Font (FontOptions (Font::getDefaultSansSerifFontName(), 13.0f, r.type == Row::Header || r.type == Row::Group ? Font::bold : Font::plain)));
        String t;
        if (col == 1) t = r.name;
        else if (col == 8) t = r.status;
        else if (col == 9) t = r.note;
        else if (r.type == Row::Header && col == 2) return;
        if (r.type == Row::Header && col == 1) { g.drawText (t, 6, 0, 2000, h, Justification::centredLeft, false); return; }
        const int x = col == 1 ? 6 + 16 * r.depth : 4;
        g.drawText (t, x, 0, w - x - 2, h, Justification::centredLeft, true);
    }
    void selectedRowsChanged (int row) override
    {
        if (row >= 0 && row < (int) rows.size() && rows[(size_t) row].type == Row::Group) groupName.setText (rows[(size_t) row].name, dontSendNotification);
    }
    Component* refreshComponentForCell (int row, int col, bool, Component* existing) override
    {
        // JUCE calls this on every selection change and scroll too: keep the control unless the rows were rebuilt,
        // otherwise a click on a row would delete the dropdown under the mouse
        const String cellSig = String (gen) + ":" + String (row) + ":" + String (col);
        if (existing != nullptr && existing->getProperties()["cell"].toString() == cellSig) return existing;
        delete existing;
        auto* c = makeCell (row, col);
        if (c != nullptr) c->getProperties().set ("cell", cellSig);
        return c;
    }
    Component* makeCell (int row, int col)
    {
        if (row < 0 || row >= (int) rows.size() || col < 2 || col > 7) return nullptr;
        const Row r = rows[(size_t) row];
        if (r.type == Row::Header) return nullptr;
        const auto& M = view.model;
        const sm::ClipCfg* clip = r.type == Row::Clip ? M.findClip (r.key) : nullptr;
        const sm::GroupCfg* grp = r.type == Row::Group ? M.group (r.group) : nullptr;
        const sm::NodeCfg* node = r.type == Row::Node ? M.findNode (r.key) : nullptr;
        const std::string key = r.key; const int gid = r.group;
        auto combo = [] { auto* c = new ComboBox(); c->setColour (ComboBox::backgroundColourId, Colour (0xff20242a)); return c; };
        auto toggle = [] (bool on) { auto* b = new ToggleButton(); b->setToggleState (on, dontSendNotification); return b; };

        if (col == 2 && clip)   // Role
        {
            auto* c = combo(); const int order[] = { 1, 2, 0, 5, 3, 4 };
            for (int ro : order) c->addItem (sm::roleName (ro), ro + 1);
            c->setSelectedId (clip->role + 1, dontSendNotification);
            c->onChange = [this, c, key] { const int ro = c->getSelectedId() - 1; edit ([key, ro] (sm::GroupsModel& m) { if (auto* x = m.findClip (key)) { x->role = ro; if (ro != st::TrackState::Double) x->ref.clear(); } }, true); };
            return c;
        }
        if (col == 3 && clip)   // Group
        {
            auto* c = combo(); c->addItem ("No group", 1);
            for (auto& g : M.groups) c->addItem (g.name, g.id + 1);
            c->setSelectedId (clip->group >= 0 && M.group (clip->group) ? clip->group + 1 : 1, dontSendNotification);
            c->onChange = [this, c, key] { const int g = c->getSelectedId() - 1; edit ([key, g] (sm::GroupsModel& m) { m.setClipGroup (key, g > 0 ? g : -1); }, true); };
            return c;
        }
        if (col == 4 && ((clip && clip->role == st::TrackState::Double) || (node && r.kind != "main")))   // Reference (loop-safe choices only)
        {
            auto* c = combo(); std::vector<std::string> keys;
            if (clip)
            {
                const int ix = r.ara >= 0 && (size_t) r.ara < view.ref.size() ? view.ref[(size_t) r.ara] : -1;
                c->addItem ("auto" + (ix >= 0 && (size_t) ix < view.ara.size() ? " (" + String (view.ara[(size_t) ix].name) + ")" : String (" (no lead)")), 1);
            }
            else c->addItem ("none", 1);
            for (int id : B.refChoices (r.node)) { keys.push_back (B.keyOf[(size_t) id]); c->addItem (B.g[id].name, (int) keys.size() + 1); }
            const std::string cur = clip ? clip->ref : node ? node->ref : std::string();
            int sel = 1; for (size_t i = 0; i < keys.size(); ++i) if (keys[i] == cur) sel = (int) i + 2;
            c->setSelectedId (sel, dontSendNotification);
            const bool isClip = clip != nullptr;
            c->onChange = [this, c, key, keys, isClip] {
                const int id = c->getSelectedId(); const std::string ref = id >= 2 && (size_t) (id - 2) < keys.size() ? keys[(size_t) (id - 2)] : std::string();
                edit ([key, ref, isClip] (sm::GroupsModel& m) { if (isClip) { if (auto* x = m.findClip (key)) x->ref = ref; } else if (auto* n = m.findNode (key)) n->ref = ref; }, isClip); };
            return c;
        }
        if (col == 5 && (clip || grp || node))   // Correct
        {
            auto* b = toggle (clip ? clip->correct : grp ? grp->correct : node->correct);
            const int type = (int) r.type;
            b->onClick = [this, b, key, gid, type] { const bool v = b->getToggleState();
                edit ([=] (sm::GroupsModel& m) { if (type == Row::Clip) { if (auto* x = m.findClip (key)) x->correct = v; } else if (type == Row::Group) { if (auto* g = m.group (gid)) g->correct = v; }
                                                 else if (auto* n = m.findNode (key)) n->correct = v; }, type != Row::Node); };
            return b;
        }
        if (col == 6 && node)   // L/R repair
        {
            auto* b = toggle (node->repair);
            b->onClick = [this, b, key] { const bool v = b->getToggleState(); edit ([key, v] (sm::GroupsModel& m) { if (auto* n = m.findNode (key)) n->repair = v; }, false); };
            return b;
        }
        if (col == 7 && (grp || node))   // Level
        {
            auto* c = combo(); levelItems (*c); c->setSelectedId (levelId (grp ? grp->levelMode : node->levelMode), dontSendNotification);
            const bool isGroup = grp != nullptr;
            c->onChange = [this, c, key, gid, isGroup] { const int v = levelOf (*c);
                edit ([=] (sm::GroupsModel& m) { if (isGroup) { if (auto* g = m.group (gid)) g->levelMode = v; } else if (auto* n = m.findNode (key)) n->levelMode = v; }, isGroup); };
            return c;
        }
        return nullptr;
    }

    ToggleButton soloProc { "Process on solo" };
    Label defLevelLabel, lookLabel, latency, linkInfo;
    ComboBox defLevel, lookahead;
    TextEditor groupName;
    TextButton newGroup { "New group" }, renameGroup { "Rename group" }, deleteGroup { "Delete group" };
    TableListBox table;
    std::vector<Row> rows;
    AmDocumentController::GroupsView view;
    sm::BuiltGraph B;
    String sig;
    int gen = 0;   // bumped when the rows are rebuilt
};

class AmEditor final : public AudioProcessorEditor, public AudioProcessorEditorARAExtension, private Timer, private ChangeListener
{
public:
    explicit AmEditor (AmProcessor& p) : AudioProcessorEditor (&p), AudioProcessorEditorARAExtension (&p), proc (p)
    {
        for (auto* t : { &table, &logView })
        {
            t->setMultiLine (true); t->setReadOnly (true); t->setScrollbarsShown (true);
            t->setFont (FontOptions (Font::getDefaultMonospacedFontName(), 12.0f, Font::plain));
            addAndMakeVisible (*t);
        }
        for (auto* b : { &relearn, &openCache, &openLog, &copyLog }) addAndMakeVisible (*b);
        // phase-3 test controls (the Studio UI replaces them in phase 4)
        presetBox.setTextWhenNothingSelected ("Preset...");
        for (int i = 0; i < (int) st::presets().size(); ++i) presetBox.addItem (st::presets()[(size_t) i].name, i + 1);
        presetBox.onChange = [this] { const int i = presetBox.getSelectedItemIndex(); if (i < 0) return; if (auto* d = registry().first()) d->applyPreset (st::presets()[(size_t) i].name); presetBox.setSelectedId (0, dontSendNotification); };
        addAndMakeVisible (presetBox);
        auto bindToggle = [this] (ToggleButton& b, const char* id) { b.onClick = [&b, id] { if (auto* d = registry().first()) d->setParam (id, b.getToggleState() ? 1.0 : 0.0); }; addAndMakeVisible (b); };
        bindToggle (bypass, "bypass"); bindToggle (doubles, "doublesOn"); bindToggle (pocket, "pocketOn"); bindToggle (delta, "delta");
        fxHere.onClick = [this] { proc.setSessionFx (fxHere.getToggleState()); };
        if (! proc.isAra()) addAndMakeVisible (fxHere);
        tabs.addTab ("Groups", Colour (0xff23262b), -1); tabs.addTab ("Debug", Colour (0xff23262b), -1); tabs.addChangeListener (this); addAndMakeVisible (tabs); addChildComponent (groups);
        relearn.onClick   = [] { if (auto* d = registry().first()) d->relearnAll(); };
        openCache.onClick = [] { cacheDir().revealToUser(); };
        openLog.onClick   = [] { logDir().getChildFile ("ara-log.txt").startAsProcess(); };
        copyLog.onClick   = [] { SystemClipboard::copyTextToClipboard (String (st::Log::get().all())); };
        setResizable (true, false);
        setSize (1240, 640);
        startTimer (400);
        timerCallback();
        showTab();
    }
    ~AmEditor() override { tabs.removeChangeListener (this); }

    void paint (Graphics& g) override { g.fillAll (Colour (0xff15171a)); }
    void resized() override
    {
        auto r = getLocalBounds().reduced (8);
        tabs.setBounds (r.removeFromTop (28)); r.removeFromTop (6);
        groups.setBounds (r);
        auto top = r.removeFromTop (28);
        for (auto* b : { &relearn, &openCache, &openLog, &copyLog }) { b->setBounds (top.removeFromLeft (140)); top.removeFromLeft (6); }
        r.removeFromTop (6);
        auto row = r.removeFromTop (28);
        presetBox.setBounds (row.removeFromLeft (260)); row.removeFromLeft (10);
        for (auto* b : { &bypass, &doubles, &pocket, &delta }) { b->setBounds (row.removeFromLeft (b == &delta ? 170 : 110)); row.removeFromLeft (4); }
        fxHere.setBounds (row.removeFromLeft (300));
        r.removeFromTop (6);
        table.setBounds (r.removeFromTop (r.getHeight() * 2 / 5));
        r.removeFromTop (6);
        logView.setBounds (r);
    }

private:
    void changeListenerCallback (ChangeBroadcaster*) override { showTab(); }
    void showTab()
    {
        const bool g = tabs.getCurrentTabIndex() == 0;
        groups.setVisible (g);
        for (auto* c : std::initializer_list<Component*> { &table, &logView, &relearn, &openCache, &openLog, &copyLog, &presetBox, &bypass, &doubles, &pocket, &delta }) c->setVisible (! g);
        fxHere.setVisible (! g && ! proc.isAra());
    }
    void timerCallback() override
    {
        auto* d = registry().first();
        const String where = proc.isAra() ? "This window: a clip (ARA). It feeds the session.\n"
                                          : "This window: a track device (the L2 node of this track / bus / return; clips join the session through Clip View > ARA).\n" + proc.engineStatus() + "\n";
        const String s = where + liveReport (d != nullptr ? d->reportDoc() : nullptr, proc.isAra() ? 0 : proc.getLinkId()) + "\n" + (d != nullptr ? d->statusText()
                                               : String ("No clips yet. In Live 13 (Arrangement): select an audio clip, open Clip View, and choose Auto Malign ARA in its ARA slot. Do this for every clip that should be in the session."));
        if (s != shownStatus) { shownStatus = s; table.setText (s, false); }
        if (d != nullptr)
        {
            const auto ps = d->stateCopy();
            bypass.setToggleState (ps.bypass != 0, dontSendNotification);
            doubles.setToggleState (ps.doublesOn != 0, dontSendNotification);
            pocket.setToggleState (ps.pocketOn != 0, dontSendNotification);
            delta.setToggleState (gDelta.load(), dontSendNotification);
        }
        fxHere.setToggleState (proc.sessionFx(), dontSendNotification);
        fxHere.setButtonText ("Play session FX here (Main track)" + String (gFxPlayers.load() > 1 ? "  [" + String (gFxPlayers.load()) + " devices on!]" : String()));
        std::vector<std::string> lines;
        serial = st::Log::get().since (serial, lines);
        if (! lines.empty())
        {
            logView.moveCaretToEnd();
            String add; for (auto& l : lines) add << l << "\n";
            logView.insertTextAtCaret (add);
            if (logView.getTotalNumChars() > 400000) logView.setText (logView.getText().getLastCharacters (200000), false);
        }
    }

    AmProcessor& proc;
    TextEditor table, logView;
    TextButton relearn { "Re-learn all" }, openCache { "Open cache folder" }, openLog { "Open log file" }, copyLog { "Copy log" };
    ComboBox presetBox;
    ToggleButton bypass { "Bypass (A/B)" }, doubles { "Doubles" }, pocket { "Pocket" }, delta { "Listen: changes only" }, fxHere { "Play session FX here (Main track)" };
    TabbedButtonBar tabs { TabbedButtonBar::TabsAtTop };
    GroupsPanel groups;
    String shownStatus;
    long serial = 0;
};

AudioProcessorEditor* AmProcessor::createEditor() { return new AmEditor (*this); }

} // namespace amara

//==============================================================================
const ARA::ARAFactory* JUCE_CALLTYPE createARAFactory()
{
    return juce::ARADocumentControllerSpecialisation::createARAFactory<amara::AmDocumentController>();
}

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new amara::AmProcessor(); }
