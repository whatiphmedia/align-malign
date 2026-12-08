// Auto Malign Studio: the standalone session. Load stems, learn them, align/malign, audition, export.
// Every edit goes through set()/setTrack()/applyPreset() so it is undoable; render() rebuilds the audio from the state.
#pragma once
#include "../phantom.h"
#include "doubles.h"
#include "graph.h"
#include "project.h"
#include "undo.h"
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <map>
#include <set>
#include <sstream>

namespace am::studio {

struct RenderResult {
    Stereo mix, original;                       // processed mix, and the untouched stems summed (A/B)
    std::vector<Stereo> stems;                  // each track after its processing (dry)
    std::vector<std::pair<std::string, Stereo>> layers;   // effect layers and native returns
    Stereo extras;                              // everything in the mix that is not a stem: effects, returns, throws, side
};
// hostMode (ARA): the host mixes the tracks. Only tracks whose audio differs from dry get a stem (others stay empty),
// `extras` is filled, and mix/original/layers are skipped (they are big copies the host does not need).
struct RenderOptions { bool hostMode = false; };

class Studio {
public:
    int sr = 44100;
    std::vector<Stereo> audio;                  // the stems as loaded
    std::vector<TrackLearn> learned;
    TrackLearn vocalsLearned;                   // the vocal stack together (phrases, gaps, notes)
    double learnedBpm = 120; Key learnedKey;
    double hostBpm = 0;                         // the host's tempo (ARA musical context); 0 = none. Order: user > host > learned
    ProjectState state;
    UndoStack<ProjectState> history;
    LearnSettings learnSettings;

    size_t length() const { return audio.empty() ? 0 : audio[0].size(); }
    double bpm() const { return tempoFor(state); }
    double tempoFor(const ProjectState& s) const { return s.bpm > 0 ? s.bpm : hostBpm > 0 ? hostBpm : learnedBpm; }
    int hostKeyTonic = -1; bool hostKeyMinor = false;   // the host's key signature (ARA); -1 = none. Order as for the tempo
    Key key() const { return keyFor(state); }
    Key keyFor(const ProjectState& s) const { return s.keyTonic >= 0 ? Key{ s.keyTonic, s.keyMinor != 0, 1 } : hostKeyTonic >= 0 ? Key{ hostKeyTonic, hostKeyMinor, 1 } : learnedKey; }

    // ------------------------------------------------------------ loading
    bool loadFiles(const std::vector<std::string>& paths) {
        audio.clear(); learned.clear(); state = {}; history.clear(); cache_.clear();
        int firstSr = 0;
        for (auto& p : paths) {
            Stereo s; WavInfo wi;
            if (!readWav(p, s, wi)) { AM_LOG(Warn) << "skipped " << p << ": " << wi.error; continue; }
            if (!firstSr) firstSr = wi.sampleRate;
            if (wi.sampleRate != firstSr) { s = resample(s, wi.sampleRate, firstSr); AM_LOG(Warn) << p << ": resampled " << wi.sampleRate << " -> " << firstSr << " Hz"; }
            TrackState t; t.path = p; t.name = std::filesystem::path(p).stem().string(); t.role = roleFromName(t.name);
            audio.push_back(std::move(s)); state.tracks.push_back(t);
            AM_LOG(Info) << "loaded " << t.name << " (" << wi.channels << " ch, " << wi.bits << " bit, " << wi.frames / (double)wi.sampleRate << " s)";
        }
        if (audio.empty()) { AM_LOG(Error) << "no usable audio files"; return false; }
        sr = firstSr; size_t n = 0; for (auto& a : audio) n = std::max(n, a.size()); for (auto& a : audio) a.resize(n);
        trimCommonPrefix();
        return true;
    }
    bool loadFolder(const std::string& dir) {
        std::vector<std::string> files;
        for (auto& e : std::filesystem::directory_iterator(dir)) {
            if (!e.is_regular_file()) continue; auto ext = e.path().extension().string(); for (auto& c : ext) c = (char)std::tolower((unsigned char)c);
            if (ext == ".wav" || ext == ".wave") files.push_back(e.path().string());
        }
        std::sort(files.begin(), files.end());
        AM_LOG(Info) << "folder " << dir << ": " << files.size() << " WAV files";
        return loadFiles(files);
    }

    // ------------------------------------------------------------ hosts that bring their own timeline audio (ARA)
    // The tracks arrive as timeline audio at `rate` (all the same length). The mix settings stay; track indices change,
    // so undo history is cleared. learned[i] may then be filled from a cache (frames only) before learnMissing().
    void setSession(std::vector<Stereo> a, std::vector<TrackState> tracks, int rate) {
        audio = std::move(a); state.tracks = std::move(tracks); state.tracks.resize(audio.size()); sr = rate;
        size_t n = 0; for (auto& x : audio) n = std::max(n, x.size()); for (auto& x : audio) x.resize(n);
        learned.assign(audio.size(), {}); vocalsLearned = {}; history.clear(); cache_.clear(); deriveKey_.clear();
        AM_LOG(Info) << "session: " << audio.size() << " tracks, " << n / (double)std::max(1, sr) << " s at " << sr << " Hz";
    }
    // Same length, same index: the next relearnSection() picks it up.
    void replaceTrackAudio(size_t i, Stereo a) { if (i >= audio.size()) return; a.resize(length()); audio[i] = std::move(a); cache_.clear(); }
    // Learns the tracks whose frames are missing; tracks with cached frames are only derived. Then roles and the session.
    void learnMissing(const std::function<void(size_t, size_t)>& progress = {}) {
        learned.resize(audio.size());
        for (size_t i = 0; i < audio.size(); ++i) {
            auto& L = learned[i];
            if (L.levelDb.empty()) { L = learnTrack(audio[i], sr, learnSettings); AM_LOG(Info) << "learned " << state.tracks[i].name << ": " << L.phrases.size() << " phrases, " << L.onsets.size() << " onsets"; }
            else { deriveTrack(L, learnSettings, audio[i].size()); refineEntrances(audio[i], L); AM_LOG(Info) << "from cache " << state.tracks[i].name << ": " << L.phrases.size() << " phrases, " << L.onsets.size() << " onsets"; }
            if (progress) progress(i + 1, audio.size());
        }
        autoRoles(); learnSession();
    }
    // Roles are never detected or guessed: only what the user sets (a tag now, the groups later). No tag = Other.
    static int roleFromName(const std::string& n) { const int t = roleTag(n); return t >= 0 ? t : TrackState::Other; }
    // 4.3: false = the host (groups UI) sets the roles and the doubles' leads; the name tags are not re-applied and a
    // double's lead is only filled in (note matching, same L1 group) where the user left it on auto (ref -1).
    bool rolesFromTags = true;
    // After a role / lead / group edit: fill the auto leads again and re-derive the vocal analysis.
    void applyRoles() { autoRoles(); learnSession(); cache_.clear(); }

    // ------------------------------------------------------------ learning
    void learnAll() {
        learned.resize(audio.size());
        for (size_t i = 0; i < audio.size(); ++i) {
            learned[i] = learnTrack(audio[i], sr, learnSettings);
            AM_LOG(Info) << "learned " << state.tracks[i].name << ": " << learned[i].phrases.size() << " phrases, " << learned[i].onsets.size() << " onsets, " << learned[i].notes.size() << " notes, active " << (int)(100 * learned[i].activeShare()) << "%";
        }
        autoRoles(); learnSession();
    }
    // Re-learn only a section (samples) of one track, or of all tracks (track = -1). Effects that depend on it re-render.
    void relearnSection(Range r, int track = -1) {
        if (learned.size() != audio.size()) { learnAll(); return; }
        r.b = std::min(r.b, length());
        for (size_t i = 0; i < audio.size(); ++i) if (track < 0 || (int)i == track) relearn(audio[i], sr, learned[i], r, learnSettings);
        learnSession(r); cache_.clear();
        AM_LOG(Info) << "re-learned " << r.a / (double)sr << "-" << r.b / (double)sr << " s" << (track >= 0 ? " on " + state.tracks[(size_t)track].name : " on all tracks");
    }

    // ------------------------------------------------------------ edits (all undoable)
    bool set(const std::string& id, double v, bool merge = true) {
        auto* p = findParam(id); if (!p) { AM_LOG(Warn) << "unknown parameter " << id; return false; }
        if (p->get(state) == std::clamp(v, p->min, p->max)) return true;
        history.push(state, p->label, merge ? id : std::string());
        p->set(state, v); AM_LOG(Debug) << "set " << id << " = " << v; return true;
    }
    bool setTrack(int i, const std::string& field, double v) {
        if (i < 0 || i >= (int)state.tracks.size()) return false;
        auto& t = state.tracks[(size_t)i]; history.push(state, t.name + ": " + field, "track" + std::to_string(i) + field);
        if (field == "gainDb") t.gainDb = v; else if (field == "pan") t.pan = std::clamp(v, -1.0, 1.0); else if (field == "mute") t.mute = v > 0.5; else if (field == "solo") t.solo = v > 0.5;
        else if (field == "role") t.role = (int)v; else if (field == "ref") t.ref = (int)v; else if (field == "sendRevDb") t.sendRevDb = v; else if (field == "sendDlyDb") t.sendDlyDb = v;
        else { AM_LOG(Warn) << "unknown track field " << field; return false; }
        AM_LOG(Debug) << "track " << t.name << " " << field << " = " << v; return true;
    }
    // After role changes the vocal stack is a different set of tracks: learn it again (worker thread).
    void relearnVocals() { learnSession(); }
    bool applyPresetNamed(const std::string& name) {
        ProjectState before = state; if (!applyPreset(state, name)) { AM_LOG(Warn) << "unknown preset " << name; return false; }
        history.push(before, "Preset: " + name); history.breakMerge(); AM_LOG(Info) << "preset " << name; return true;
    }
    bool undo() { const auto l = history.undoLabel(); if (!history.undo(state)) return false; AM_LOG(Info) << "undo: " << l; return true; }
    bool redo() { const auto l = history.redoLabel(); if (!history.redo(state)) return false; AM_LOG(Info) << "redo: " << l; return true; }

    // ------------------------------------------------------------ save / load the session file
    bool saveProject(const std::string& path) const { std::ofstream f(path); f << toJson(state); AM_LOG(Info) << "saved " << path; return (bool)f; }
    bool loadProject(const std::string& path) {
        std::ifstream f(path); std::stringstream ss; ss << f.rdbuf(); ProjectState s;
        if (!fromJson(ss.str(), s)) { AM_LOG(Error) << "cannot read session " << path; return false; }
        std::vector<std::string> paths; for (auto& t : s.tracks) paths.push_back(t.path);
        if (!loadFiles(paths)) return false;
        for (size_t i = 0; i < s.tracks.size() && i < state.tracks.size(); ++i) { auto keepName = state.tracks[i].name; state.tracks[i] = s.tracks[i]; if (state.tracks[i].name.empty()) state.tracks[i].name = keepName; }
        auto tracks = state.tracks; state = s; state.tracks = tracks; learnAll();
        for (size_t i = 0; i < s.tracks.size() && i < state.tracks.size(); ++i) { state.tracks[i].role = s.tracks[i].role; state.tracks[i].ref = s.tracks[i].ref; }
        history.clear(); AM_LOG(Info) << "opened session " << path; return true;
    }

    // ------------------------------------------------------------ render
    RenderResult render() { return render(state); }
    // Renders from a snapshot of the state, so an app can keep editing `state` on its UI thread while a worker renders.
    // (Caches and learned data are only touched by the thread that renders/learns.)
    RenderResult render(const ProjectState& snap, RenderOptions opt = {}) {
        RenderResult R; const size_t n = length(); const ProjectState& s = snap; const bool host = opt.hostMode;
        if (cache_.size() > 64) cache_.clear();
        R.stems.assign(audio.size(), Stereo(host ? 0 : n));
        bool anySolo = false; for (auto& t : s.tracks) anySolo |= t.solo;
        auto audible = [&](size_t i) { return !s.tracks[i].mute && (!anySolo || s.tracks[i].solo); };
        const float master = (float)dbToGain(s.masterDb);
        if (!host) { R.mix = Stereo(n); R.original = Stereo(n); for (size_t i = 0; i < audio.size(); ++i) if (audible(i)) R.original.add(audio[i]); R.original.scale(master); }
        if (s.bypass) { R.mix = R.original; return R; }
        R.extras = Stereo(n);
        Stereo side(n);   // side-only content (L = +, R = -)
        auto gains = [&](size_t i, float& gl, float& gr) { const auto& t = s.tracks[i]; const double g = dbToGain(t.gainDb); gl = (float)(g * std::min(1.0, 1.0 - t.pan)); gr = (float)(g * std::min(1.0, 1.0 + t.pan)); };
        // in host mode only these tracks get a stem: the rest are the dry audio (with gain/pan, added on the fly)
        auto processed = [&](size_t i) { const auto& t = s.tracks[i];
            return t.correct && ((s.doublesOn && t.role == TrackState::Double && t.ref >= 0 && t.ref < (int)audio.size()) || (s.pocketOn && t.role == TrackState::Beat)); };
        auto addTrack = [&](Stereo& dst, size_t i, float g = 1.f) {
            if (R.stems[i].size()) { dst.add(R.stems[i], g); return; }
            float gl, gr; gains(i, gl, gr); const auto& x = audio[i]; for (size_t k = 0; k < n; ++k) { dst.L[k] += x.L[k] * gl * g; dst.R[k] += x.R[k] * gr * g; } };
        // tracks with gain/pan
        for (size_t i = 0; i < audio.size(); ++i) {
            if (!audible(i) || (host && !processed(i))) continue;
            Stereo x = audio[i]; float gl, gr; gains(i, gl, gr);
            for (size_t k = 0; k < n; ++k) { x.L[k] *= gl; x.R[k] *= gr; }
            R.stems[i] = std::move(x);
        }
        // doubles: flam fix + split against their reference
        if (s.doublesOn)
            for (size_t i = 0; i < audio.size(); ++i) {
                const auto& t = s.tracks[i];
                if (t.role != TrackState::Double || t.ref < 0 || t.ref >= (int)audio.size() || !audible(i)) continue;
                const auto& src = R.stems[i]; double el = 0, er = 0; for (size_t k = 0; k < n; ++k) { el += (double)src.L[k] * src.L[k]; er += (double)src.R[k] * src.R[k]; }
                const double gl = std::sqrt(el / n), gr = std::sqrt(er / n), tot = gl + gr + 1e-12; const float pl = (float)(gl / tot), pr = (float)(gr / tot), cg = 0.5f * (pl + pr);
                auto& sp = doublesFor(s, (int)i, t.ref, s.flamAmount, src);
                Stereo y(n);
                for (size_t k = 0; k < n; ++k) {
                    const float c = sp.common[k], d = (float)(sp.difference[k] * s.agreement);
                    if (s.diffSideOnly) { y.L[k] = c * cg; y.R[k] = c * cg; side.L[k] += (pl >= pr ? 1.f : -1.f) * (float)s.diffWidth * d * cg; }
                    else if (s.doublesKeepPan) { y.L[k] = (c + d) * pl; y.R[k] = (c + d) * pr; }
                    else { y.L[k] = c * cg + d * pl; y.R[k] = c * cg + d * pr; }
                }
                R.stems[i] = std::move(y);
            }
        if (s.doublesOn && (s.explicitGroups || s.levelMode >= 0)) levelStage(s, R, audible, gains);
        // sums
        Stereo vocals(n), beat(n), revIn(n), dlyIn(n);
        for (size_t i = 0; i < audio.size(); ++i) {
            if (!audible(i)) continue; const auto& t = s.tracks[i];
            if (t.role == TrackState::Lead || t.role == TrackState::Double || t.role == TrackState::Other) addTrack(vocals, i);
            if (t.role == TrackState::Beat) addTrack(beat, i);
            if (t.sendRevDb > -100) addTrack(revIn, i, (float)dbToGain(t.sendRevDb));
            if (t.sendDlyDb > -100) addTrack(dlyIn, i, (float)dbToGain(t.sendDlyDb));
        }
        for (size_t k = 0; k < n; ++k) { vocals.L[k] += side.L[k]; vocals.R[k] -= side.L[k]; }
        // the vocal bus = the voices plus their printed effects (they overlap): what the beat's pocket is shaped around
        Stereo vocalBus = vocals; for (size_t i = 0; i < audio.size(); ++i) if (audible(i) && s.tracks[i].role == TrackState::PrintedFx) addTrack(vocalBus, i);
        rederiveIfNeeded(s); const auto& VL = vocalsLearned; const auto singing = singingGate(VL, n);
        // phase pocket on the beat tracks
        if (s.pocketOn && beat.energy() > 0) {
            PocketSettings ps; ps.amount = s.pocketAmount; ps.attackMs = s.pocketAttackMs; ps.releaseMs = s.pocketReleaseMs; auto pb = pocketFx(beat, vocalBus, ps, sr);
            for (size_t i = 0; i < audio.size(); ++i) if (audible(i) && s.tracks[i].role == TrackState::Beat) R.stems[i] = Stereo(n);
            for (size_t i = 0; i < audio.size(); ++i) if (audible(i) && s.tracks[i].role == TrackState::Beat) { R.stems[i] = pb; break; }
            if (!host) R.layers.push_back({ "Phase pocket (beat)", pb });
        }
        // producer effects on the vocal source
        Stereo fxSum(n);
        Stereo src; if (s.fxSource >= 0 && s.fxSource < (int)audio.size()) { src = Stereo(n); addTrack(src, (size_t)s.fxSource); } else src = vocals;
        rederiveIfNeeded(s);
        TriggerSettings trig; trig.minPhraseS = s.trigMinPhraseS; trig.minEntranceDb = s.trigMinEntranceDb; trig.sustainedOnly = s.trigSustainedOnly; trig.everyN = s.trigEveryN; trig.probability = s.trigProbability; trig.dynamics = s.trigDynamics;
        const TrackLearn SL = applyTriggers((s.fxSource >= 0 && s.fxSource < (int)learned.size()) ? learned[(size_t)s.fxSource] : vocalsLearned, trig);
        const TrackLearn VT = applyTriggers(vocalsLearned, trig);
        auto addLayer = [&](const std::string& name, Stereo y) { fxSum.add(y); if (!host) R.layers.push_back({ name, std::move(y) }); };
        if (s.freezeOn) { FreezeSettings f; f.gapsOnly = s.freezeGaps; f.level = s.freezeLevel; addLayer("Freeze", freezeFx(src, SL, f)); }
        if (s.shimmerOn) { ShimmerSettings h; h.semitones = s.shimSemis; h.formant = s.shimFormant; h.tiltDbOct = s.shimTilt; h.breath = s.shimBreath; h.insideOut = s.shimInsideOut; h.level = s.shimLevel; addLayer("Shimmer", shimmerFx(src, h, sr)); }
        if (s.rollOn) addLayer("Roll", rollFx(src, SL, rollSettings(s), tempoFor(s), sr));
        if (s.rrOn) { ReverseReverbSettings rr; rr.sourceS = s.rrSourceS; rr.maxPreS = s.rrMaxPreS; rr.level = s.rrLevel; rr.decayS = s.rrDecayS; rr.landMs = s.rrLandMs; rr.shape = s.rrShape;
            if (s.rrSwellSync) rr.maxPreS = 4.0 / divFromIndex(s.rrSwellDiv) * 60.0 / (tempoFor(s));
            addLayer("Reverse reverb", reverseReverbFx(src, SL, rr, sr)); }
        if (s.responseOn) { ResponseSettings rs; rs.kind = (ResponseSettings::Kind)s.responseKind; rs.level = s.responseLevel; rs.attackMs = s.responseAttackMs; rs.releaseS = s.responseReleaseS; rs.bleed = s.responseBleed; rs.bleedDuckDb = s.responseDuckDb; addLayer("Call and response", responseFx(src, SL, rs, tempoFor(s), sr)); }
        if (s.ghostOn) addLayer("Ghost notes", ghostNotes(src, SL, s));
        revIn.add(fxSum, (float)dbToGain(s.fxSendRevDb));
        // native returns
        // the reverb is the slowest part: reuse it while its input and settings are unchanged
        const Reverb& rvb = reverb(s); const std::string rk = revKey_ + "|" + std::to_string(audioHash(revIn));
        if (rk != revOutKey_) { revOut_ = rvb.process(revIn); revOutKey_ = rk; }
        Stereo rev = revOut_; rev.scale((float)dbToGain(s.revLevelDb));
        if (s.gapReverbOn) for (size_t k = 0; k < n; ++k) { const float d = (float)(1 - s.gapDuck * singing[k]); rev.L[k] *= d; rev.R[k] *= d; }
        DelaySettings ds; ds.time = { true, divFromIndex(s.dlyDiv), false, s.dlyDotted > 0.5 }; ds.feedback = s.dlyFeedback;
        const double tempo = tempoFor(s);
        Stereo dly = delayFx(dlyIn, ds, tempo, sr); dly.scale((float)dbToGain(s.dlyLevelDb));
        if (!host && revIn.energy() > 0) R.layers.push_back({ "Reverb return", rev });
        if (!host && dlyIn.energy() > 0) R.layers.push_back({ "Delay return", dly });
        if (s.throwsOn) {
            ThrowSettings ts; ts.delay.time = { true, divFromIndex(s.throwDiv), false, s.throwDotted > 0.5 }; ts.delay.feedback = s.throwFeedback; ts.level = s.throwLevel; ts.falloff = (ThrowSettings::Falloff)s.throwFalloff; ts.fadeS = s.throwFadeS; ts.darken = s.throwDarken > 0.5;
            Stereo th = throwsFx(vocals, VT, ts, tempo, sr); R.extras.add(th); if (!host) R.layers.push_back({ "Delay throws", std::move(th) });
        }
        for (size_t k = 0; k < n; ++k) { R.extras.L[k] += side.L[k]; R.extras.R[k] -= side.L[k]; }
        R.extras.add(fxSum); R.extras.add(rev); R.extras.add(dly);
        if (host) { AM_LOG(Debug) << "rendered (host) " << n / (double)sr << " s, extras peak " << gainToDb(R.extras.peak()) << " dBFS"; return R; }
        // mix
        for (size_t i = 0; i < audio.size(); ++i) if (audible(i)) R.mix.add(R.stems[i]);
        R.mix.add(R.extras); R.mix.scale(master);
        AM_LOG(Debug) << "rendered " << n / (double)sr << " s, " << R.layers.size() << " layers, peak " << gainToDb(R.mix.peak()) << " dBFS";
        return R;
    }

    // ------------------------------------------------------------ the whole graph, offline (phase 4.1)
    // L1 = render() (doubles, group level stage); then each L2 node: L/R repair (gated) -> alignment (engine: Part B, passes
    // through); then Main: L3 repair -> session FX -> level match to the unprocessed mix. Solo with "Process on solo" OFF:
    // soloed tracks play dry (no L1, no L2) and the session FX are left out.
    GraphResult renderGraph(const ProjectState& s, const SessionGraph& g, const GraphOptions& o = {}) {
        GraphResult G; const size_t n = length(); G.order = g.order(); G.l2.assign(audio.size(), Stereo());
        bool anySolo = false; for (auto& t : s.tracks) anySolo |= t.solo;
        const bool dryOnSolo = anySolo && !o.processOnSolo; const float master = (float)dbToGain(s.masterDb);
        auto audible = [&](size_t i) { return !s.tracks[i].mute && (!anySolo || s.tracks[i].solo); };
        auto dry = [&](size_t i) { const auto& t = s.tracks[i]; const double gg = dbToGain(t.gainDb); const float gl = (float)(gg * std::min(1.0, 1.0 - t.pan)), gr = (float)(gg * std::min(1.0, 1.0 + t.pan));
            Stereo x = audio[i]; for (size_t k = 0; k < n; ++k) { x.L[k] *= gl; x.R[k] *= gr; } return x; };
        G.unprocessed = Stereo(n); for (size_t i = 0; i < audio.size(); ++i) if (audible(i)) G.unprocessed.add(dry(i));
        if (s.bypass) { G.mix = G.unprocessed; G.mix.scale(master); G.unprocessed.scale(master); return G; }
        const RenderResult R = render(s);   // L1 (every audible track has a stem in this mode)
        Stereo mixIn(n);
        for (int id : G.order) {
            const auto& nd = g[id]; if (nd.level != NodeLevel::L2 || nd.track < 0 || nd.track >= (int)audio.size()) continue;
            const size_t i = (size_t)nd.track; if (!audible(i)) continue;
            const bool asDry = dryOnSolo && s.tracks[i].solo;
            Stereo x = asDry ? dry(i) : R.stems[i];
            if (!asDry && nd.set.repair) x = repairNode(x, sr, nd.set.creative, o.gate);
            mixIn.add(x); G.l2[i] = std::move(x);
        }
        MainOptions mo; mo.processOnSolo = o.processOnSolo; mo.gate = o.gate;
        if (const int m = g.mainNode(); m >= 0) { mo.repair = g[m].set.repair; mo.levelMode = g[m].set.levelMode; }
        G.mix = processMain(mixIn, R.extras, G.unprocessed, sr, mo, anySolo, &G.main);
        G.mix.scale(master); G.unprocessed.scale(master);
        AM_LOG(Info) << "graph: " << G.order.size() << " nodes, Main level " << num(G.main.levelDb) << " dB" << (G.main.fxAdded ? "" : " (session FX left out: solo)");
        return G;
    }

    bool exportAll(const std::string& dir, const RenderResult& R, bool asFloat = false) const {
        std::filesystem::create_directories(dir); bool ok = true; char nm[16];
        for (size_t i = 0; i < R.stems.size(); ++i) { std::snprintf(nm, sizeof nm, "%02d ", (int)i + 1); ok &= writeWav(dir + "/" + nm + safe(state.tracks[i].name) + ".wav", R.stems[i], sr, asFloat); }
        for (auto& l : R.layers) ok &= writeWav(dir + "/FX " + safe(l.first) + ".wav", l.second, sr, asFloat);
        ok &= writeWav(dir + "/Mix.wav", R.mix, sr, asFloat);
        LogLine(ok ? Log::Info : Log::Error) << "exported to " << dir << (ok ? "" : " (some files failed)");
        return ok;
    }

    std::string summary() const {
        std::ostringstream o; o << "tempo " << bpm() << " BPM, key " << key().name() << "\n";
        for (size_t i = 0; i < state.tracks.size(); ++i) {
            const auto& t = state.tracks[i]; static const char* rn[] = { "other", "lead", "double", "beat", "return", "printed fx" };
            o << "  " << i << " " << t.name << ": " << rn[std::clamp(t.role, 0, 5)];
            if (t.role == TrackState::Double && t.ref >= 0) o << " of " << state.tracks[(size_t)t.ref].name;
            o << "\n";
        }
        return o.str();
    }

private:
    struct SplitCache { std::vector<float> common, difference; };
    std::map<std::string, SplitCache> cache_;

    static std::string safe(std::string s) { for (auto& c : s) if (std::string("/\\:*?\"<>|").find(c) != std::string::npos) c = '_'; return s; }
    static Stereo resample(const Stereo& x, int from, int to) {
        const double r = (double)from / to; Stereo y((size_t)(x.size() / r));
        for (size_t i = 0; i < y.size(); ++i) { y.L[i] = sampleAt(x.L, i * r); y.R[i] = sampleAt(x.R, i * r); }
        return y;
    }
    void trimCommonPrefix() {
        // stems exported from a DAW share a name prefix ("mean w hook 2 lead ..."): drop it for display
        if (state.tracks.size() < 2) return;
        std::string p = state.tracks[0].name;
        for (auto& t : state.tracks) { size_t k = 0; while (k < p.size() && k < t.name.size() && p[k] == t.name[k]) ++k; p.resize(k); }
        const size_t cut = p.find_last_of(' '); if (cut == std::string::npos || cut < 3) return;
        for (auto& t : state.tracks) {
            if (t.name.size() > cut + 1) t.name = t.name.substr(cut + 1);
            size_t k = 0; while (k < t.name.size() && std::isdigit((unsigned char)t.name[k])) ++k;   // a leftover take/version number ("2 lead ...")
            if (k && k < t.name.size() && t.name[k] == ' ') t.name = t.name.substr(k + 1);
        }
    }
public:
    // Role tags in a track name: [lead] [double] [harmony] (or [vocal]) [beat] [fx] (printed effect) [return] (real return track),
    // or a name that is exactly one of those words. -1 = no tag.
    // A [double] is attached to the lead it matches best; [harmony] is a vocal that is never grouped as a double.
    static int roleTag(std::string n) {
        for (auto& c : n) c = (char)std::tolower((unsigned char)c);
        // a name that is exactly a role word counts as its tag too (an explicit label, not a guess): "lead", "double", "fx"...
        { std::string w = n; w.erase(0, w.find_first_not_of(" \t")); w.erase(w.find_last_not_of(" \t") + 1); for (const char* r : { "lead", "double", "harmony", "vocal", "other", "beat", "fx", "return" }) if (w == r) { n += " [" + w + "]"; break; } }
        auto has = [&](const char* k) { return n.find(k) != std::string::npos; };
        if (has("[lead")) return TrackState::Lead; if (has("[double")) return TrackState::Double; if (has("[harmony") || has("[vocal") || has("[other")) return TrackState::Other;
        if (has("[beat")) return TrackState::Beat; if (has("[return")) return TrackState::Return; if (has("[fx")) return TrackState::PrintedFx; return -1;
    }
private:
    // Roles are set by the user (tags in the name now; the groups UI later). Nothing is detected: this only applies the tags
    // and attaches each double to a lead (the one it shares the most notes with, when there are several).
    void autoRoles() {
        std::vector<int> tag(state.tracks.size()); bool anyTag = false;
        if (rolesFromTags) for (size_t i = 0; i < state.tracks.size(); ++i) { tag[i] = roleTag(state.tracks[i].name); if (tag[i] >= 0) { state.tracks[i].role = tag[i]; anyTag = true; } }
        const auto userRef = [&](size_t d) { const int r = state.tracks[d].ref; return !rolesFromTags && r >= 0 && r < (int)state.tracks.size() && r != (int)d; };
        for (size_t d = 0; d < state.tracks.size(); ++d) if (state.tracks[d].role == TrackState::Double && !userRef(d)) state.tracks[d].ref = -1;
        const auto sameGroup = [&](size_t a, size_t b) { return !state.explicitGroups || state.tracks[a].group == state.tracks[b].group; };
        // tagged doubles: the lead (tagged or detected) they share the most notes with
        auto sameNotes = [&](size_t d, size_t r) { const auto &A = learned[d], &B = learned[r]; size_t same = 0;
            for (size_t t = 0; t < std::min(A.f0.size(), B.f0.size()); ++t) if (A.f0[t] > 0 && B.f0[t] > 0 && std::abs(1200 * std::log2(A.f0[t] / B.f0[t])) < 50) ++same; return same; };
        for (size_t d = 0; d < state.tracks.size(); ++d) {
            if (state.tracks[d].role != TrackState::Double || state.tracks[d].ref >= 0) continue; size_t best = 0; int ref = -1;
            for (size_t r = 0; r < state.tracks.size(); ++r) if (r != d && state.tracks[r].role == TrackState::Lead && sameGroup(d, r)) { const size_t m = sameNotes(d, r); if (ref < 0 || m > best) { best = m; ref = (int)r; } }
            state.tracks[d].ref = ref; if (ref < 0) AM_LOG(Warn) << state.tracks[d].name << " is a double but there is no lead: tag one track [lead]";
        }
        AM_LOG(Info) << "roles" << (anyTag ? " (name tags applied)" : "") << ":\n" << summary();
    }
    void learnSession(Range r = {}) {
        // the vocal stack together
        Stereo voc(length()); bool any = false;
        for (size_t i = 0; i < audio.size(); ++i) { const int ro = state.tracks[i].role; if (ro == TrackState::Lead || ro == TrackState::Double || ro == TrackState::Other) { voc.add(audio[i]); any = true; } }
        if (any) { if (r.len() && vocalsLearned.levelDb.size()) relearn(voc, sr, vocalsLearned, r, learnSettings); else vocalsLearned = learnTrack(voc, sr, learnSettings); vocAudio_ = voc; }
        // tempo from the beat if there is one, else from everything; key likewise
        std::vector<const TrackLearn*> tl; Stereo keySrc(length());
        for (size_t i = 0; i < audio.size(); ++i) if (state.tracks[i].role == TrackState::Beat) { tl.push_back(&learned[i]); keySrc.add(audio[i]); }
        if (tl.empty()) for (size_t i = 0; i < audio.size(); ++i) if (state.tracks[i].role != TrackState::Return) { tl.push_back(&learned[i]); keySrc.add(audio[i]); }
        learnedBpm = learnTempo(tl); learnedKey = learnKey(keySrc.mono(), sr);
        AM_LOG(Info) << "session: tempo " << learnedBpm << " BPM, key " << learnedKey.name() << ", vocal phrases " << vocalsLearned.phrases.size() << ", gaps " << vocalsLearned.gaps.size();
    }
    SplitCache& doublesFor(const ProjectState& st, int d, int ref, double flam, const Stereo& srcNow) {
        const std::string k = std::to_string(d) + "|" + std::to_string(ref) + "|" + num(flam) + "|" + num(st.tracks[(size_t)d].gainDb) + "|" + num(st.tracks[(size_t)d].pan);
        auto it = cache_.find(k); if (it != cache_.end()) return it->second;
        std::vector<float> m(srcNow.size()), rm(srcNow.size());
        for (size_t i = 0; i < m.size(); ++i) { m[i] = srcNow.L[i] + srcNow.R[i]; rm[i] = audio[(size_t)ref].L[i] + audio[(size_t)ref].R[i]; }
        FlamReport rep; auto f = flamFix(m, rm, learned[(size_t)ref], learned[(size_t)d], sr, flam, &rep);
        auto sp = split(f, rm);
        AM_LOG(Info) << "doubles: " << st.tracks[(size_t)d].name << " -> " << st.tracks[(size_t)ref].name << ": overall " << rep.overallMs << " ms, " << rep.moved << "/" << rep.considered
                     << " syllables moved, consonant alignment " << rep.alignBefore << " -> " << rep.alignAfter;
        return cache_[k] = { std::move(sp.common), std::move(sp.difference) };
    }
    RollSettings rollSettings(const ProjectState& s) const {
        RollSettings r; r.mode = (RollSettings::Mode)s.rollMode; r.level = s.rollLevel;
        r.start = s.rollStartMs > 0 ? Timing{ false, 8, false, false, s.rollStartMs } : Timing{ true, divFromIndex(s.rollStartDiv) };
        r.end = s.rollEndMs > 0 ? Timing{ false, 8, false, false, s.rollEndMs } : Timing{ true, divFromIndex(s.rollEndDiv) };
        auto& M = r.mods;
        M.pitch = { s.modPitchA, s.modPitchB, s.modPitch > 0 }; M.filterHz = { s.modFilterA, s.modFilterB, s.modFilter > 0 }; M.drive = { s.modDriveA, s.modDriveB, s.modDrive > 0 };
        M.levelDb = { s.modLevelA, s.modLevelB, s.modLevel > 0 }; M.gate = { s.modGateA, s.modGateB, s.modGate > 0 }; M.crush = { s.modCrushA, s.modCrushB, s.modCrush > 0 };
        M.stereo = { s.modStereoA, s.modStereoB, s.modStereo > 0 }; M.reverse = s.modReverse > 0;
        return r;
    }
    const Reverb& reverb(const ProjectState& s) {
        const std::string k = num(s.revDecayS) + num(s.revLowCut) + num(s.revHighCut) + num(s.revWidth);
        if (k != revKey_) { ReverbSettings rs; rs.decayS = s.revDecayS; rs.lowCutHz = s.revLowCut; rs.highCutHz = s.revHighCut; rs.width = s.revWidth; rev_.build(rs, sr); revKey_ = k; }
        return rev_;
    }
    Stereo ghostNotes(const Stereo& src, const TrackLearn& SL, const ProjectState& s) {
        PhantomNotes pn; pn.prepare(sr); PhantomParams p; p.huggins = false; p.assist = (float)s.ghostAssist; p.drive = (float)s.ghostDrive; p.constant = true; p.attackMs = 60; p.releaseMs = 1200; pn.setParams(p);
        size_t notes = 0;
        if (s.ghostFromKey) {
            const Key k = keyFor(s); const int root = 60 + k.tonic; for (int iv : { 0, k.minor ? 3 : 4, 7 }) { pn.noteOn(root + iv, 0.8f, 0); ++notes; }
        } else for (auto& nt : SL.notes) { const int m = nt.midi + (int)std::lround(s.ghostRegister); pn.noteOn(m, nt.vel, (int64_t)nt.start); pn.noteOff(m, (int64_t)(nt.start + nt.len)); ++notes; }
        Stereo y = src; const int B = 512;
        for (size_t pos = 0; pos < y.size(); pos += B) pn.process(y.L.data() + pos, y.R.data() + pos, nullptr, nullptr, (int)std::min<size_t>(B, y.size() - pos));
        for (size_t i = 0; i < y.size(); ++i) { y.L[i] -= src.L[i]; y.R[i] -= src.R[i]; }
        y.scale((float)dbToGain(s.ghostLevelDb)); AM_LOG(Debug) << "ghost notes: " << notes << " notes"; return y;
    }
    Reverb rev_; std::string revKey_, revOutKey_; Stereo revOut_;
    struct LvCache { std::string key; std::vector<std::vector<float>> B; std::vector<double> MB; };
    std::map<int, LvCache> lv_;   // level stage cache, per L1 group (the key holds the members, so a changed group re-measures)
    // ---------------------------------------------------------------- level stage (after the doubles)
    // Aligned voices reinforce each other, so the vocal group gets louder and the doubles more forward. levelMode 1 solves
    // one gain per vocal-group source (lead, double, other, printed FX) so each one's share of the group sum (<x_i,S>/<S,S>,
    // 100 Hz-8 kHz) and the sum's level return to the recording's; levelMode 0 matches each source to its own level.
    static std::vector<float> bandMono(const Stereo& x, int sr) { return levelBand(x, sr); }
public:
    static std::vector<float> bandMonoPublic(const Stereo& x, int sr) { return bandMono(x, sr); }
private:
    template <class Aud, class Gains>
    void levelStage(const ProjectState& s, RenderResult& R, Aud audible, Gains gains) {
        // every L1 group of the session graph (the vocal sources from the roles, or the groups the user made: 4.3)
        const SessionGraph graph = SessionGraph::fromProject(s);
        for (int grp : graph.l1Groups()) levelStageGroup(s, graph, grp, R, audible, gains);
    }
    template <class Aud, class Gains>
    void levelStageGroup(const ProjectState& s, const SessionGraph& graph, int grp, RenderResult& R, Aud audible, Gains gains) {
        const size_t n = length(); std::vector<size_t> G; bool processed = false;
        const int mode = graph[grp].set.levelMode; if (mode < 0) return;
        auto& C = lv_[grp]; auto& lvKey_ = C.key; auto& lvB_ = C.B; auto& lvMB_ = C.MB;
        for (int ti : graph.l1Tracks(grp)) { const size_t i = (size_t)ti; if (audible(i)) { G.push_back(i); processed |= s.tracks[i].role == TrackState::Double && R.stems[i].size(); } }
        if (!processed || G.size() < 2) return;
        auto stemOrDry = [&](size_t i) { if (R.stems[i].size()) return R.stems[i]; Stereo x = audio[i]; float gl, gr; gains(i, gl, gr); for (size_t k = 0; k < n; ++k) { x.L[k] *= gl; x.R[k] *= gr; } return x; };
        const size_t m = G.size();
        // the recording's side (band signals + their Gram matrix) only changes with the tracks or their gain/pan: cached
        std::string key = std::to_string(n); for (size_t i : G) { float gl, gr; gains(i, gl, gr); key += "|" + std::to_string(i) + ":" + num(gl) + "," + num(gr); }
        auto dot = [&](const std::vector<float>& x, const std::vector<float>& y) { double v = 0; for (size_t k = 0; k < n; ++k) v += (double)x[k] * y[k]; return v; };
        if (key != lvKey_) {
            lvB_.assign(m, {}); for (size_t j = 0; j < m; ++j) { Stereo d = audio[G[j]]; float gl, gr; gains(G[j], gl, gr); for (size_t k = 0; k < n; ++k) { d.L[k] *= gl; d.R[k] *= gr; } lvB_[j] = bandMono(d, sr); }
            lvMB_.assign(m * m, 0); for (size_t a = 0; a < m; ++a) for (size_t b = a; b < m; ++b) lvMB_[a * m + b] = lvMB_[b * m + a] = dot(lvB_[a], lvB_[b]);
            lvKey_ = key;
        }
        const auto& MB = lvMB_;
        // the processed side: only the stems that changed need new band signals; pairs of unchanged ones reuse the Gram
        std::vector<std::vector<float>> A(m); std::vector<bool> ch(m);
        for (size_t j = 0; j < m; ++j) { ch[j] = R.stems[G[j]].size() > 0; if (ch[j]) A[j] = bandMono(R.stems[G[j]], sr); }
        std::vector<double> MA(m * m);
        for (size_t a = 0; a < m; ++a) for (size_t b = a; b < m; ++b)
            MA[a * m + b] = MA[b * m + a] = (!ch[a] && !ch[b]) ? MB[a * m + b] : dot(ch[a] ? A[a] : lvB_[a], ch[b] ? A[b] : lvB_[b]);
        std::vector<double> g = levelGains(mode, MB, MA, m);
        std::ostringstream o; o << "level stage (" << (mode == 1 ? "balance as recorded" : "own level") << "):";
        for (size_t j = 0; j < m; ++j) {
            o << " " << s.tracks[G[j]].name << " " << num(gainToDb(g[j])) << " dB;";
            if (std::abs(gainToDb(g[j])) < 0.05) continue;
            Stereo x = stemOrDry(G[j]); x.scale((float)g[j]); R.stems[G[j]] = std::move(x);
        }
        AM_LOG(Info) << o.str();
    }
    static uint64_t audioHash(const Stereo& x) { uint64_t h = 1469598103934665603ull ^ x.size(); auto mix = [&](const std::vector<float>& v) { for (float f : v) { uint32_t b; std::memcpy(&b, &f, 4); h = (h ^ b) * 1099511628211ull; } }; mix(x.L); mix(x.R); return h; } Stereo vocAudio_; std::string deriveKey_;
    // the sensitivity and gap/phrase lengths only change what is derived from the learned frames: re-derive, no re-learn
    void rederiveIfNeeded(const ProjectState& st) {
        const std::string k = num(st.trigSensitivity) + "|" + num(st.trigMinGapS);
        if (k == deriveKey_ || learned.size() != audio.size()) return;
        learnSettings.onDb = (float)st.trigSensitivity; learnSettings.offDb = (float)st.trigSensitivity + 6; learnSettings.minGapS = (float)st.trigMinGapS;
        for (size_t i = 0; i < audio.size(); ++i) { deriveTrack(learned[i], learnSettings, audio[i].size()); refineEntrances(audio[i], learned[i]); }
        if (vocAudio_.size()) { deriveTrack(vocalsLearned, learnSettings, vocAudio_.size()); refineEntrances(vocAudio_, vocalsLearned); }
        deriveKey_ = k; AM_LOG(Info) << "triggers: sensitivity " << st.trigSensitivity << " dB, shortest gap " << st.trigMinGapS << " s -> " << vocalsLearned.gaps.size() << " gaps";
    }
};

} // namespace am::studio
