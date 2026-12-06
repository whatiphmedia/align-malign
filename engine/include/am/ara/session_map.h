// Auto Malign ARA (phase 2): how an ARA document becomes a Studio session. No JUCE here, so it is unit-tested.
//   Layout    what the host has: tracks (region sequences) holding regions (a source range placed on the timeline).
//   assemble  one track's timeline audio from the sources (already at the session rate).
//   cacheKey  a hash of everything a track's learned frames depend on: the region layout, the sources' persistent IDs,
//             sample counts and rates, the session rate and the learn version. Same key = same frames. Not the session
//             length: a longer/shorter session only adds/removes silent frames at the end (fitFrames).
//   frames    the learned frames (level, consonant band, flux, pitch) saved to / loaded from the disk cache.
#pragma once
#include "../studio/learn.h"
#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <functional>
#include <string>
#include <vector>

namespace am::ara {
using studio::Range;
using studio::Stereo;
using studio::TrackLearn;

constexpr int kLearnVersion = 1;          // bump when learnFrames changes: old cache files stop matching
constexpr double kLengthStepS = 30.0;     // the session length grows in steps, so small edits at the end don't rebuild everything

struct RegionInfo {
    std::string sourceId, sourceSig;      // persistent ID; "<samples>@<rate>" so a re-recorded file at the same path differs
    double srcStart = 0, srcDur = 0;      // seconds in the source
    double playStart = 0, playDur = 0;    // seconds on the host timeline
    bool operator==(const RegionInfo& o) const { return sourceId == o.sourceId && sourceSig == o.sourceSig && srcStart == o.srcStart && srcDur == o.srcDur && playStart == o.playStart && playDur == o.playDur; }
    bool operator!=(const RegionInfo& o) const { return !(*this == o); }
    double end() const { return playStart + playDur; }
};

struct TrackInfo {
    std::string key, name;                // key: stable across edits (the host's sequence name + order)
    int order = 0;
    bool lane = false;                    // a take lane: kept in the layout, not a session track
    std::vector<RegionInfo> regions;
    double end() const { double e = 0; for (auto& r : regions) e = std::max(e, r.end()); return e; }
    bool sameRegions(const TrackInfo& o) const { return regions == o.regions; }
};

struct Layout {
    std::vector<TrackInfo> tracks;
    bool operator==(const Layout& o) const {
        if (tracks.size() != o.tracks.size()) return false;
        for (size_t i = 0; i < tracks.size(); ++i) { const auto &a = tracks[i], &b = o.tracks[i]; if (a.key != b.key || a.name != b.name || a.lane != b.lane || a.regions != b.regions) return false; }
        return true;
    }
    bool operator!=(const Layout& o) const { return !(*this == o); }
    // Session tracks: not lanes, at least one region, in host order.
    std::vector<const TrackInfo*> sessionTracks() const {
        std::vector<const TrackInfo*> v; for (auto& t : tracks) if (!t.lane && !t.regions.empty()) v.push_back(&t);
        std::stable_sort(v.begin(), v.end(), [](auto* a, auto* b) { return a->order < b->order; }); return v;
    }
    size_t length(int sr) const {
        double e = 0; for (auto* t : sessionTracks()) e = std::max(e, t->end());
        const double steps = std::ceil(std::max(e, 1.0) / kLengthStepS);
        return (size_t)(steps * kLengthStepS * sr);
    }
};

// Live names sequences "<track#>-<name>": show the name alone.
inline std::string displayName(const std::string& seqName) {
    size_t k = 0; while (k < seqName.size() && std::isdigit((unsigned char)seqName[k])) ++k;
    if (k > 0 && k + 1 < seqName.size() && seqName[k] == '-') return seqName.substr(k + 1);
    return seqName;
}
// Live 13: track sequences have order index*65536, take lanes order+1 and "<track> - Lane".
inline bool isLane(const std::string& seqName, int order) {
    return (order % 65536) != 0 || seqName.find(" - Lane") != std::string::npos;
}

// The timeline range (samples) where two versions of a track differ: the union of the regions only one of them has.
inline Range changedRange(const TrackInfo& before, const TrackInfo& after, int sr) {
    double a = 1e300, b = -1e300;
    auto take = [&](const RegionInfo& r) { a = std::min(a, r.playStart); b = std::max(b, r.end()); };
    for (auto& r : before.regions) if (std::find(after.regions.begin(), after.regions.end(), r) == after.regions.end()) take(r);
    for (auto& r : after.regions) if (std::find(before.regions.begin(), before.regions.end(), r) == before.regions.end()) take(r);
    if (b < a) return {};
    return { (size_t)std::max(0.0, std::floor(a * sr)), (size_t)std::max(0.0, std::ceil(b * sr)) };
}

// One track's audio on the timeline. `source(id)` gives the source at `sr` (nullptr = not loaded yet: that region stays
// silent and counts in *missing). A region whose timeline duration differs from its source duration (warped/stretched)
// is varispeeded to fit (approximate; counted in *stretched).
inline Stereo assemble(const TrackInfo& t, const std::function<const Stereo*(const std::string&)>& source, int sr, size_t length,
                       int* missing = nullptr, int* stretched = nullptr) {
    Stereo y(length);
    for (auto& r : t.regions) {
        const Stereo* s = source(r.sourceId);
        if (!s) { if (missing) ++*missing; continue; }
        const double p0 = r.playStart * sr, s0 = r.srcStart * sr;
        const double ratio = r.playDur > 0 ? r.srcDur / r.playDur : 1.0;
        const bool vari = std::abs(ratio - 1.0) > 1e-4; if (vari && stretched) ++*stretched;
        const size_t a = (size_t)std::max(0.0, std::round(p0)), b = std::min(length, (size_t)std::max(0.0, std::round(p0 + r.playDur * sr)));
        for (size_t i = a; i < b; ++i) {
            const double sp = s0 + (i - p0) * ratio;
            if (sp < 0) continue;
            if (!vari) { const size_t k = (size_t)std::llround(sp); if (k >= s->size()) break; y.L[i] += s->L[k]; y.R[i] += s->R[k]; }
            else { if (sp >= s->size() - 1) break; y.L[i] += studio::sampleAt(s->L, sp); y.R[i] += studio::sampleAt(s->R, sp); }
        }
    }
    return y;
}

// ------------------------------------------------------------ cache keys
inline uint64_t fnv1a(const std::string& s, uint64_t h = 1469598103934665603ull) { for (unsigned char c : s) { h ^= c; h *= 1099511628211ull; } return h; }
inline std::string cacheKey(const TrackInfo& t, int sr) {
    std::string s = "v" + std::to_string(kLearnVersion) + "|" + std::to_string(sr);
    char b[160];
    for (auto& r : t.regions) {   // sample-exact positions, so float noise in seconds does not change the key
        std::snprintf(b, sizeof b, "|%lld,%lld,%lld,%lld", (long long)std::llround(r.srcStart * sr), (long long)std::llround(r.srcDur * sr), (long long)std::llround(r.playStart * sr), (long long)std::llround(r.playDur * sr));
        s += "|" + r.sourceId + "#" + r.sourceSig + b;
    }
    char out[17]; std::snprintf(out, sizeof out, "%016llx", (unsigned long long)fnv1a(s)); return out;
}

// ------------------------------------------------------------ learned frames on disk
namespace detail {
inline bool put(std::FILE* f, const void* p, size_t n) { return std::fwrite(p, 1, n, f) == n; }
inline bool get(std::FILE* f, void* p, size_t n) { return std::fread(p, 1, n, f) == n; }
inline bool putVec(std::FILE* f, const std::vector<float>& v) { const uint64_t n = v.size(); return put(f, &n, 8) && (n == 0 || put(f, v.data(), n * 4)); }
inline bool getVec(std::FILE* f, std::vector<float>& v) { uint64_t n = 0; if (!get(f, &n, 8) || n > (1ull << 31)) return false; v.resize((size_t)n); return n == 0 || get(f, v.data(), (size_t)n * 4); }
} // namespace detail

// Writes to "<path>.tmp" then renames, so a crash never leaves a half file under the real name.
inline bool saveFrames(const std::string& path, const TrackLearn& L) {
    const std::string tmp = path + ".tmp"; std::FILE* f = std::fopen(tmp.c_str(), "wb"); if (!f) return false;
    const int32_t head[5] = { 0x464c4d41 /* AMLF */, kLearnVersion, L.sr, L.hopL, L.hopF };
    const bool ok = detail::put(f, head, sizeof head) && detail::putVec(f, L.levelDb) && detail::putVec(f, L.hfDb) && detail::putVec(f, L.flux) && detail::putVec(f, L.f0);
    std::fclose(f); std::remove(path.c_str());
    if (!ok || std::rename(tmp.c_str(), path.c_str()) != 0) { std::remove(tmp.c_str()); return false; }
    return true;
}
// Fits cached frames to a session of `length` samples: cut, or extend with the last frame (the track's trailing
// silence, since the session always ends after the last region). Returns false if the frames don't fit at all.
inline bool fitFrames(TrackLearn& L, size_t length) {
    if (L.hopL <= 0 || L.hopF <= 0 || L.levelDb.empty() || L.hfDb.empty() || L.f0.size() != L.levelDb.size() || L.flux.size() != L.hfDb.size()) return false;
    const size_t nL = length / (size_t)L.hopL + 1, nF = length / (size_t)L.hopF + 1;
    L.levelDb.resize(nL, L.levelDb.back()); L.f0.resize(nL, L.f0.back()); L.hfDb.resize(nF, L.hfDb.back()); L.flux.resize(nF, L.flux.back());
    return true;
}

// Frames only: the caller derives (deriveTrack + refineEntrances) with its own settings and audio.
inline bool loadFrames(const std::string& path, TrackLearn& L) {
    std::FILE* f = std::fopen(path.c_str(), "rb"); if (!f) return false;
    int32_t head[5] = {}; TrackLearn t;
    bool ok = detail::get(f, head, sizeof head) && head[0] == 0x464c4d41 && head[1] == kLearnVersion;
    if (ok) { t.sr = head[2]; t.hopL = head[3]; t.hopF = head[4]; ok = detail::getVec(f, t.levelDb) && detail::getVec(f, t.hfDb) && detail::getVec(f, t.flux) && detail::getVec(f, t.f0); }
    std::fclose(f); if (ok) L = std::move(t); return ok;
}


// ------------------------------------------------------------ phase 3: playback of the processed session
// A region plays its track's processed stem only if the render was made with the region where it is now.
inline bool samePlacement(const RegionInfo& r, const std::string& id, double srcStart, double srcDur, double playStart, double playDur) {
    const double e = 1e-7;
    return r.sourceId == id && std::abs(r.srcStart - srcStart) < e && std::abs(r.srcDur - srcDur) < e
        && std::abs(r.playStart - playStart) < e && std::abs(r.playDur - playDur) < e;
}
inline bool renderedHere(const std::vector<RegionInfo>& rendered, const std::string& id, double srcStart, double srcDur, double playStart, double playDur) {
    for (auto& r : rendered) if (samePlacement(r, id, srcStart, srcDur, playStart, playDur)) return true;
    return false;
}
// The host's tempo map: (seconds, quarter position) entries -> the first segment's BPM; *varies when later segments differ by > 0.05 BPM.
inline double tempoFromEntries(const std::vector<std::pair<double, double>>& tq, bool* varies = nullptr) {
    if (varies) *varies = false;
    double first = 0;
    for (size_t i = 1; i < tq.size(); ++i) {
        const double dt = tq[i].first - tq[i - 1].first, dq = tq[i].second - tq[i - 1].second; if (dt <= 0 || dq <= 0) continue;
        const double b = 60.0 * dq / dt;
        if (first <= 0) first = b; else if (varies && std::abs(b - first) > 0.05) *varies = true;
    }
    return first;
}
// An ARA key signature (root on the circle of fifths, C = 0, G = 1, F = -1; 12 interval flags from the root) -> pitch class + minor.
inline int pitchClassFromFifths(int root) { return ((root * 7) % 12 + 12) % 12; }
inline bool minorFromIntervals(const unsigned char* iv) { return iv && iv[3] && !iv[4]; }
} // namespace am::ara
