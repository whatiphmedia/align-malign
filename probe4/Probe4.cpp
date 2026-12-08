// Auto Malign Probe4 (milestone 4.0, see claude/plan-phase4-graph.md). Plain VST3 (no ARA), separate from the real plugin.
//   P2  song position across instances under PDC: every instance writes its input into a shared ring keyed by the
//       host's song-sample position; the analysis thread cross-correlates pairs -> lag in samples (0 = positions agree).
//   P4  jitter: at each block start an instance checks how far every other instance has written; the worst shortfall
//       = minimum lookahead. Bypass: "Latency" param + "Report 0 when bypassed"; runs show whether Live re-compensates.
//   P1/P3 IPC: one process-wide UDP listener on 127.0.0.1:47864 logs what the Extension / Remote Script send and maps
//       Link IDs to instances.
// Output: Documents/Auto Malign Probe4/probe4-summary.txt (rewritten every 2 s) + probe4-log.txt (events).
#include <JuceHeader.h>
#include <array>
#include <climits>
#include <atomic>
#include <map>

namespace {
constexpr int kSlots = 16;
constexpr int kRingBits = 18, kRing = 1 << kRingBits;   // ~5.9 s at 44.1 kHz
constexpr int kWin = 16384, kMaxLag = 8192, kFftOrder = 15; // 2^15 = 32768 >= kWin + kMaxLag
constexpr int kPort = 47864;

int64_t nowUs() { return juce::Time::getHighResolutionTicks() * 1000000 / juce::Time::getHighResolutionTicksPerSecond(); }

juce::File outDir() {
    auto d = juce::File::getSpecialLocation(juce::File::userDocumentsDirectory).getChildFile("Auto Malign Probe4");
    d.createDirectory();
    return d;
}

struct Log {
    std::mutex m;
    void line(const juce::String& s) {
        std::lock_guard<std::mutex> g(m);
        outDir().getChildFile("probe4-log.txt").appendText(juce::Time::getCurrentTime().toString(false, true, true, true) + "  " + s + "\n");
    }
};
Log& logger() { static Log l; return l; }

// One slot per instance. Slots are never freed (rings stay allocated), so other threads can read them without races
// on lifetime: a slot is only marked unused.
struct Slot {
    std::atomic<bool> used{ false };
    std::atomic<int> linkId{ 0 };
    std::atomic<int64_t> writtenEnd{ INT64_MIN };   // song sample position one past the last written sample
    std::atomic<int64_t> lastProcUs{ 0 }, lastBypUs{ 0 };
    std::atomic<int> reportedLatency{ 0 }, latencyParam{ 0 }, minBlock{ 1 << 30 }, maxBlock{ 0 };
    std::atomic<bool> offlineSeen{ false }, playing{ false };
    std::atomic<int> blocksSinceTick{ 0 }, offlineSinceTick{ 0 };
    bool offlineTick = false;                  // analysis thread only: offline blocks since the last tick
    bool freshTick = false;                    // analysis thread only   // catches exports shorter than the 1 s analysis tick
    std::atomic<int64_t> bypassCalls{ 0 }, locates{ 0 };
    std::atomic<double> sampleRate{ 0 };
    // max shortfall (samples) of every other slot when this slot starts a block: [other]
    std::array<std::atomic<int64_t>, kSlots> maxDeficit{};
    std::array<std::atomic<int64_t>, kSlots> deficitBlocks{};   // blocks where the other slot was behind
    std::array<std::atomic<int64_t>, kSlots> checkedBlocks{};
    std::vector<float> ring;
    std::vector<int64_t> stamp;
    juce::String trackName;   // set by the IPC thread under Hub::m
    void reset() {
        writtenEnd = INT64_MIN; lastProcUs = 0; lastBypUs = 0; reportedLatency = 0; latencyParam = 0;
        minBlock = 1 << 30; maxBlock = 0; offlineSeen = false; playing = false; bypassCalls = 0; locates = 0;
        for (auto& a : maxDeficit) a = INT64_MIN;
        for (auto& a : deficitBlocks) a = 0;
        for (auto& a : checkedBlocks) a = 0;
        if (ring.empty()) { ring.assign(kRing, 0.f); stamp.assign(kRing, INT64_MIN); }
        else std::fill(stamp.begin(), stamp.end(), INT64_MIN);
        trackName.clear();
    }
    void resetDeficits() {
        for (auto& a : maxDeficit) a = INT64_MIN;
        for (auto& a : deficitBlocks) a = 0;
        for (auto& a : checkedBlocks) a = 0;
    }
};

struct PairStat { int n = 0; int lagMin = INT_MAX, lagMax = INT_MIN, lagLast = 0; double corr = 0; };
struct InstSnap { int linkId = 0; juce::String track; int lat = 0, latParam = 0; juce::String state; int64_t bypassCalls = 0; };
struct Run {
    juce::Time start; double seconds = 0; bool offline = false; int minBlock = 0, maxBlock = 0; double sr = 0;
    std::map<std::pair<int, int>, PairStat> lags;          // slot pair -> lag of the second vs the first
    std::map<std::pair<int, int>, int64_t> deficit;        // (waiting slot, other slot) -> max shortfall
    std::map<std::pair<int, int>, double> deficitShare;    // share of blocks with a shortfall
    std::map<int, InstSnap> inst;
};

struct TrackInfo { juce::String json; };

class Hub : private juce::Thread {
public:
    static Hub& get() { static Hub h; return h; }
    std::array<Slot, kSlots> slots;
    std::mutex m;   // guards runs, ipc state, slot trackName

    int claim(int linkId) {
        std::lock_guard<std::mutex> g(m);
        for (int i = 0; i < kSlots; ++i) {
            bool f = false;
            if (!slots[i].used.load() && slots[i].used.compare_exchange_strong(f, true)) {
                slots[i].reset();
                slots[i].linkId = linkId;
                if (++users_ == 1) startThreads();
                logger().line("instance " + juce::String(i) + " created, Link ID " + juce::String(linkId));
                return i;
            }
        }
        return -1;
    }
    void release(int i) {
        if (i < 0) return;
        bool stop = false;
        {
            std::lock_guard<std::mutex> g(m);
            slots[i].used = false;
            logger().line("instance " + juce::String(i) + " removed");
            stop = (--users_ == 0);
        }
        if (stop) stopThreads();   // last instance: stop here, never during DLL unload
    }

private:
    Hub() : juce::Thread("AM Probe4 analysis") {}
    int users_ = 0;
    std::unique_ptr<juce::Thread> ipc_;
    std::vector<Run> runs_;
    bool inRun_ = false;
    int64_t idleSinceUs_ = 0;
    // IPC
    int64_t msgCount_ = 0, soloMsgs_ = 0, setMsgs_ = 0, probeMsgs_ = 0;
    double ipcLagSum_ = 0, ipcLagMax_ = 0; int ipcLagN_ = 0;
    std::map<juce::String, int64_t> bySender_;
    std::map<juce::String, juce::String> senderInfo_;   // sender -> hello text
    juce::StringArray soloEvents_;                       // last solo changes
    juce::String lastSet_[2];                            // [extension, remote script] compact routing text
    std::map<int, juce::String> linkMatch_;              // linkId -> "track (sender)"
    bool bindOk_ = false;

    struct Ipc : juce::Thread {
        Hub& h; Ipc(Hub& hub) : juce::Thread("AM Probe4 IPC"), h(hub) {}
        void run() override {
            juce::DatagramSocket s(false);
            h.bindOk_ = s.bindToPort(kPort, "127.0.0.1");
            logger().line(h.bindOk_ ? "IPC: listening on UDP 127.0.0.1:" + juce::String(kPort) : "IPC: bind FAILED on port " + juce::String(kPort));
            std::vector<char> buf(65536);
            while (!threadShouldExit()) {
                if (s.waitUntilReady(true, 200) != 1) continue;
                juce::String ip; int port = 0;
                const int n = s.read(buf.data(), (int)buf.size() - 1, false, ip, port);
                if (n > 0) h.onMessage(juce::String::fromUTF8(buf.data(), n));
            }
        }
    };

    void startThreads() {
        runs_.clear(); inRun_ = false;
        msgCount_ = soloMsgs_ = setMsgs_ = probeMsgs_ = 0; ipcLagSum_ = ipcLagMax_ = 0; ipcLagN_ = 0;
        bySender_.clear(); senderInfo_.clear(); soloEvents_.clear(); linkMatch_.clear();
        logger().line("---- Probe4 0.1.0 session start ----");
        ipc_ = std::make_unique<Ipc>(*this);
        ipc_->startThread();
        startThread();
    }
    void stopThreads() {
        stopThread(3000);
        if (ipc_) { ipc_->stopThread(3000); ipc_.reset(); }
        writeSummary();
    }

    // ---------------------------------------------------------------- IPC messages
    // {"src":"ext"|"rs", "type":"hello"|"set"|"solo"|"probe", "t": ms since epoch, ...}
    void onMessage(const juce::String& text) {
        const auto v = juce::JSON::parse(text);
        const double now = (double)juce::Time::currentTimeMillis();
        std::lock_guard<std::mutex> g(m);
        ++msgCount_;
        const juce::String src = v["src"].toString().isEmpty() ? "?" : v["src"].toString();
        const juce::String type = v["type"].toString();
        ++bySender_[src + ":" + type];
        if (v.hasProperty("t")) {
            const double lag = now - (double)v["t"];
            if (lag >= 0 && lag < 60000) { ipcLagSum_ += lag; ipcLagMax_ = std::max(ipcLagMax_, lag); ++ipcLagN_; }
        }
        if (type == "hello") {
            senderInfo_[src] = v["info"].toString();
            logger().line("IPC hello from " + src + ": " + v["info"].toString());
        } else if (type == "solo") {
            ++soloMsgs_;
            const juce::String e = src + " " + v["how"].toString() + ": " + v["text"].toString();
            soloEvents_.add(juce::Time::getCurrentTime().toString(false, true, true, true) + " " + e);
            while (soloEvents_.size() > 12) soloEvents_.remove(0);
            logger().line("IPC solo " + e);
        } else if (type == "set") {
            ++setMsgs_;
            lastSet_[src == "rs" ? 1 : 0] = v["text"].toString();
            logger().line("IPC set from " + src + ":\n" + v["text"].toString());
        } else if (type == "probe") {   // {track, value (normalised 0..1)} for one Probe4 device
            ++probeMsgs_;
            const int id = juce::roundToInt((double)v["value"] * 100000.0);
            const juce::String track = v["track"].toString();
            linkMatch_[id] = track + " (" + src + ")";
            for (auto& s : slots)
                if (s.used && s.linkId == id && s.trackName != track) {
                    s.trackName = track;
                    logger().line("IPC: Link ID " + juce::String(id) + " -> track " + track + " via " + src);
                }
        }
    }

    // ---------------------------------------------------------------- analysis
    void run() override {
        juce::dsp::FFT fft(kFftOrder);
        std::vector<float> a(2 << kFftOrder), b(2 << kFftOrder);
        int64_t lastSummary = 0;
        while (!threadShouldExit()) {
            wait(1000);
            const int64_t now = nowUs();
            std::vector<int> act;
            for (int i = 0; i < kSlots; ++i)
            {
                const bool fresh = slots[i].freshTick = slots[i].blocksSinceTick.exchange(0) > 0;
                const bool off = slots[i].offlineTick = slots[i].offlineSinceTick.exchange(0) > 0;  // Live calls plugins while stopped too
                if (slots[i].used && (slots[i].playing || off) && (fresh || now - slots[i].lastProcUs < 300000)) act.push_back(i);
            }
            {
                std::lock_guard<std::mutex> g(m);
                if (act.empty()) {
                    if (inRun_ && now - idleSinceUs_ > 500000) {
                        inRun_ = false; logger().line("run " + juce::String((int)runs_.size()) + " ended");
                        for (auto& x : slots) { x.offlineSeen = false; x.minBlock = 1 << 30; x.maxBlock = 0; }  // per run (4.1b fix)
                    }
                } else {
                    idleSinceUs_ = now;
                    if (!inRun_) {
                        inRun_ = true; runs_.push_back({}); runs_.back().start = juce::Time::getCurrentTime();
                        for (auto& s : slots) s.resetDeficits();
                        if (runs_.size() > 30) runs_.erase(runs_.begin());
                        logger().line("run " + juce::String((int)runs_.size()) + " started");
                    }
                    Run& r = runs_.back();
                    r.seconds += 1.0;
                    for (int i : act) {
                        auto& s = slots[i];
                        r.offline = r.offline || s.offlineTick;
                        r.minBlock = r.minBlock ? std::min(r.minBlock, s.minBlock.load()) : s.minBlock.load();
                        r.maxBlock = std::max(r.maxBlock, s.maxBlock.load());
                        r.sr = s.sampleRate;
                    }
                    for (int i = 0; i < kSlots; ++i) {
                        auto& s = slots[i];
                        if (!s.used) continue;
                        InstSnap sn;
                        sn.linkId = s.linkId; sn.track = s.trackName; sn.lat = s.reportedLatency; sn.latParam = s.latencyParam;
                        sn.bypassCalls = s.bypassCalls;
                        const bool proc = s.freshTick || now - s.lastProcUs < 300000, byp = now - s.lastBypUs < 300000;
                        sn.state = byp ? "bypassed(processBlockBypassed)" : proc ? "processing" : "NOT CALLED";
                        r.inst[i] = sn;
                        for (int j = 0; j < kSlots; ++j) {
                            const int64_t c = s.checkedBlocks[j];
                            if (c <= 0) continue;
                            r.deficit[{ i, j }] = std::max(r.deficit.count({ i, j }) ? r.deficit[{ i, j }] : INT64_MIN, s.maxDeficit[j].load());
                            r.deficitShare[{ i, j }] = (double)s.deficitBlocks[j] / (double)c;
                        }
                    }
                }
            }
            for (size_t x = 0; x < act.size(); ++x)
                for (size_t y = x + 1; y < act.size(); ++y) correlate(fft, a, b, act[x], act[y]);
            if (now - lastSummary > 2000000) { lastSummary = now; writeSummary(); }
        }
    }

    // Lag of slot j's signal vs slot i's, over the newest window both have written at the same song positions.
    void correlate(juce::dsp::FFT& fft, std::vector<float>& a, std::vector<float>& b, int i, int j) {
        auto& si = slots[i]; auto& sj = slots[j];
        const int64_t end = std::min(si.writtenEnd.load(), sj.writtenEnd.load()) - 256;
        const int64_t st = end - kWin;
        if (st < 0) return;
        double ea = 0, eb = 0;
        for (int n = 0; n < kWin; ++n) {
            const int64_t p = st + n; const int k = (int)(p & (kRing - 1));
            if (si.stamp[k] != p || sj.stamp[k] != p) return;   // not both written (locate, stop): skip this tick
        }
        const int N = 1 << kFftOrder;
        std::fill(a.begin(), a.end(), 0.f); std::fill(b.begin(), b.end(), 0.f);
        for (int n = 0; n < kWin; ++n) {
            const int k = (int)((st + n) & (kRing - 1));
            a[n] = si.ring[k]; b[n] = sj.ring[k];
            ea += (double)a[n] * a[n]; eb += (double)b[n] * b[n];
        }
        if (ea / kWin < 1e-8 || eb / kWin < 1e-8) return;   // silence: nothing to measure
        fft.performRealOnlyForwardTransform(a.data()); fft.performRealOnlyForwardTransform(b.data());
        // R = IFFT(B * conj(A)): R[k] = sum a[n] b[n+k] -> peak at k = d when b is a delayed by d
        for (int k = 0; k <= N / 2; ++k) {
            const float ar = a[2 * k], ai = a[2 * k + 1], br = b[2 * k], bi = b[2 * k + 1];
            b[2 * k] = br * ar + bi * ai; b[2 * k + 1] = bi * ar - br * ai;
        }
        fft.performRealOnlyInverseTransform(b.data());
        int best = 0; float bv = -1e30f;
        for (int k = -kMaxLag; k <= kMaxLag; ++k) { const float c = b[(k + N) % N]; if (c > bv) { bv = c; best = k; } }
        // time-domain coefficient at the found lag (re-read the rings: a/b were overwritten by the FFT)
        double xy = 0, xx = 0, yy = 0;
        for (int n = 0; n < kWin; ++n) {
            const int m2 = n + best; if (m2 < 0 || m2 >= kWin) continue;
            const float x = si.ring[(size_t)((st + n) & (kRing - 1))], y = sj.ring[(size_t)((st + m2) & (kRing - 1))];
            xy += (double)x * y; xx += (double)x * x; yy += (double)y * y;
        }
        const double corr = (xx > 0 && yy > 0) ? xy / std::sqrt(xx * yy) : 0;
        std::lock_guard<std::mutex> g(m);
        if (runs_.empty()) return;
        auto& ps = runs_.back().lags[{ i, j }];
        ++ps.n; ps.lagMin = std::min(ps.lagMin, best); ps.lagMax = std::max(ps.lagMax, best); ps.lagLast = best; ps.corr = corr;
    }

    juce::String name(int i, const Run* r = nullptr) {
        juce::String t = slots[i].trackName;
        if (r && r->inst.count(i) && r->inst.at(i).track.isNotEmpty()) t = r->inst.at(i).track;
        return "#" + juce::String(i) + (t.isNotEmpty() ? "(" + t + ")" : "(id " + juce::String(slots[i].linkId.load()) + ")");
    }

    void writeSummary() {
        std::lock_guard<std::mutex> g(m);
        juce::String s;
        s << "Auto Malign Probe4 0.1.0 summary, " << juce::Time::getCurrentTime().toString(true, true, true, true) << "\n";
        s << "Paste this whole file back. Lags/deficits in samples.\n\n";
        s << "P1/P3 IPC: UDP 127.0.0.1:" << kPort << " bind " << (bindOk_ ? "OK" : "FAILED") << ", " << (int)msgCount_ << " messages";
        for (auto& [k, n] : bySender_) s << ", " << k << "=" << (int)n;
        s << "\n  delivery delay (sender clock -> plugin): avg " << (ipcLagN_ ? juce::String(ipcLagSum_ / ipcLagN_, 1) : juce::String("-"))
          << " ms, max " << juce::String(ipcLagMax_, 1) << " ms\n";
        for (auto& [k, info] : senderInfo_) s << "  hello " << k << ": " << info << "\n";
        s << "  solo changes (" << (int)soloMsgs_ << " msgs), newest last:\n";
        for (auto& e : soloEvents_) s << "    " << e << "\n";
        for (int k = 0; k < 2; ++k)
            if (lastSet_[k].isNotEmpty()) s << "  routing from " << (k ? "Remote Script" : "Extension") << ":\n" << lastSet_[k] << "\n";
        s << "  P3 Link ID matches: ";
        int matched = 0, live = 0;
        for (auto& sl : slots) if (sl.used) { ++live; if (linkMatch_.count(sl.linkId)) ++matched; }
        s << matched << "/" << live << " live instances";
        for (auto& [id, t] : linkMatch_) s << "; " << id << "->" << t;
        s << "\n\nRuns (one per play/export):\n";
        for (size_t n = 0; n < runs_.size(); ++n) {
            const Run& r = runs_[n];
            s << "run " << (int)n + 1 << " " << r.start.toString(false, true, true, true) << ", ~" << (int)r.seconds << " s, "
              << (r.offline ? "OFFLINE (export)" : "realtime") << ", sr " << (int)r.sr << ", block " << r.minBlock << ".." << r.maxBlock << "\n";
            for (auto& [i, in] : r.inst)
                s << "  " << name(i, &r) << ": Latency param " << in.latParam << ", reported " << in.lat << ", " << in.state
                  << ", processBlockBypassed calls " << (int)in.bypassCalls << "\n";
            for (auto& [p, ps] : r.lags)
                s << "  P2 lag " << name(p.second, &r) << " vs " << name(p.first, &r) << ": " << ps.lagMin
                  << (ps.lagMin != ps.lagMax ? ".." + juce::String(ps.lagMax) : juce::String()) << " (" << ps.n << " windows, corr "
                  << juce::String(ps.corr, 2) << ")\n";
            for (auto& [p, d] : r.deficit) {
                if (d == INT64_MIN) continue;
                const double share = r.deficitShare.count(p) ? r.deficitShare.at(p) : 0;
                s << "  P4 when " << name(p.first, &r) << " starts a block, " << name(p.second, &r) << " is behind by max "
                  << (int)d << " (" << (r.maxBlock ? juce::String((double)d / r.maxBlock, 2) : "-") << " blocks), behind in "
                  << juce::String(share * 100, 1) << "% of blocks\n";
            }
        }
        outDir().getChildFile("probe4-summary.txt").replaceWithText(s);
    }
};

// ---------------------------------------------------------------- the plugin
class Probe4 : public juce::AudioProcessor, private juce::Timer {
public:
    Probe4()
        : AudioProcessor(BusesProperties().withInput("In", juce::AudioChannelSet::stereo()).withOutput("Out", juce::AudioChannelSet::stereo())) {
        linkId_ = juce::Random::getSystemRandom().nextInt({ 1, 99999 });
        addParameter(pLink_ = new juce::AudioParameterFloat(juce::ParameterID{ "linkid", 1 }, "Link ID", juce::NormalisableRange<float>(0.f, 1.f), 0.f));
        addParameter(pLat_ = new juce::AudioParameterChoice(juce::ParameterID{ "latency", 1 }, "Latency", juce::StringArray{ "0", "1024", "4096" }, 0));
        addParameter(pZero_ = new juce::AudioParameterBool(juce::ParameterID{ "zerobyp", 1 }, "Report 0 when bypassed", true));
        addParameter(pByp_ = new juce::AudioParameterBool(juce::ParameterID{ "bypass", 1 }, "Bypass", false));
        slot_ = Hub::get().claim(linkId_);
        startTimer(50);
    }
    ~Probe4() override { stopTimer(); Hub::get().release(slot_); }

    juce::AudioProcessorParameter* getBypassParameter() const override { return pByp_; }
    const juce::String getName() const override { return "Auto Malign Probe4"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return {}; }
    void changeProgramName(int, const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override { return new juce::GenericAudioProcessorEditor(*this); }
    void getStateInformation(juce::MemoryBlock&) override {}   // a fresh Link ID per load (copies must differ)
    void setStateInformation(const void*, int) override {}
    bool isBusesLayoutSupported(const BusesLayout& l) const override {
        return l.getMainInputChannelSet() == l.getMainOutputChannelSet() && !l.getMainInputChannelSet().isDisabled();
    }

    void prepareToPlay(double sr, int) override {
        if (slot_ >= 0) Hub::get().slots[slot_].sampleRate = sr;
        delay_.setSize(2, 8192); delay_.clear(); dpos_ = 0;
    }
    void releaseResources() override {}

    void processBlock(juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override { process(buf, false); }
    void processBlockBypassed(juce::AudioBuffer<float>& buf, juce::MidiBuffer&) override { process(buf, true); }

private:
    juce::AudioParameterFloat* pLink_ = nullptr;
    juce::AudioParameterChoice* pLat_ = nullptr;
    juce::AudioParameterBool* pZero_ = nullptr;
    juce::AudioParameterBool* pByp_ = nullptr;
    int linkId_ = 0, slot_ = -1;
    juce::AudioBuffer<float> delay_;
    int dpos_ = 0;
    std::atomic<int> wantLatency_{ 0 };

    static int latencyOf(int idx) { return idx == 1 ? 1024 : idx == 2 ? 4096 : 0; }

    // Message thread: publish the Link ID, apply latency changes (bypassed + "Report 0" -> 0).
    void timerCallback() override {
        const float want = (float)linkId_ / 100000.f;
        if (std::abs(pLink_->get() - want) > 1e-7f) pLink_->setValueNotifyingHost(pLink_->convertTo0to1(want));
        if (slot_ < 0) return;
        auto& s = Hub::get().slots[slot_];
        const int64_t now = nowUs();
        const bool byp = pByp_->get() || now - s.lastBypUs < 200000;
        const bool notCalled = s.lastProcUs.load() && now - s.lastProcUs > 300000 && now - s.lastBypUs > 300000;
        const int L = latencyOf(pLat_->getIndex());
        const int rep = (pZero_->get() && (byp || notCalled)) ? 0 : L;
        s.latencyParam = L;
        if (rep != getLatencySamples()) {
            setLatencySamples(rep);
            logger().line("instance " + juce::String(slot_) + " reports latency " + juce::String(rep) + " (param " + juce::String(L) +
                          (byp ? ", bypassed" : notCalled ? ", process not called" : "") + ")");
        }
        s.reportedLatency = getLatencySamples();
    }

    void process(juce::AudioBuffer<float>& buf, bool bypassed) {
        const int n = buf.getNumSamples();
        if (slot_ < 0 || n <= 0) return;
        auto& hub = Hub::get();
        auto& s = hub.slots[slot_];
        const int64_t t = nowUs();
        (bypassed ? s.lastBypUs : s.lastProcUs) = t;
        if (bypassed) ++s.bypassCalls; else s.lastBypUs = 0;
        if (isNonRealtime()) s.offlineSeen = true;
        ++s.blocksSinceTick;
        if (isNonRealtime()) ++s.offlineSinceTick;
        s.minBlock = std::min(s.minBlock.load(), n); s.maxBlock = std::max(s.maxBlock.load(), n);

        int64_t pos = -1; bool playing = false;
        if (auto* ph = getPlayHead())
            if (auto p = ph->getPosition()) { playing = p->getIsPlaying(); if (auto ts = p->getTimeInSamples()) pos = *ts; }
        s.playing = playing && pos >= 0;

        if (s.playing) {
            // P4: how far behind is every other instance at the moment this one starts this block?
            const int64_t need = pos + n;
            for (int j = 0; j < kSlots; ++j) {
                if (j == slot_) continue;
                auto& o = hub.slots[j];
                if (!o.used || !o.playing || t - o.lastProcUs > 300000) continue;
                const int64_t def = need - o.writtenEnd.load();
                if (def > 1 << 20 || def < -(1 << 20)) continue;   // other instance not in the same play run
                ++s.checkedBlocks[j];
                if (def > 0) ++s.deficitBlocks[j];
                int64_t prev = s.maxDeficit[j].load();
                while (def > prev && !s.maxDeficit[j].compare_exchange_weak(prev, def)) {}
            }
            // P2: input, keyed by song position
            if (s.writtenEnd.load() != pos && s.writtenEnd.load() != INT64_MIN) ++s.locates;
            const int ch = buf.getNumChannels();
            for (int i = 0; i < n; ++i) {
                float v = 0; for (int c = 0; c < ch; ++c) v += buf.getReadPointer(c)[i];
                const int k = (int)((pos + i) & (kRing - 1));
                s.ring[(size_t)k] = v / (float)std::max(1, ch); s.stamp[(size_t)k] = pos + i;
            }
            s.writtenEnd = pos + n;
        }

        // audio: delay by the reported latency (bypassed + reported 0 -> pass straight through)
        const int L = getLatencySamples();
        if (L <= 0) return;
        const int size = delay_.getNumSamples();
        for (int c = 0; c < std::min(2, buf.getNumChannels()); ++c) {
            auto* d = delay_.getWritePointer(c); auto* x = buf.getWritePointer(c);
            int w = dpos_;
            for (int i = 0; i < n; ++i) {
                d[w] = x[i];
                x[i] = d[(w - L + size) % size];
                w = (w + 1) % size;
            }
        }
        dpos_ = (dpos_ + n) % size;
    }
};
} // namespace

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Probe4(); }
