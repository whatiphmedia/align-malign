// Auto Malign ARA phase 2: layout -> session mapping (no host needed): names/lanes, changed ranges, timeline assembly,
// cache keys, the frames cache round trip, and the Studio entry points (setSession, learnMissing, relearnSection).
#include "am/ara/resample.h"
#include "am/ara/session_map.h"
#include <chrono>
#include "am/studio/studio.h"
#include <cstdio>
#include <filesystem>
using namespace am;

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("  [%s] %s\n", ok ? "PASS" : "FAIL", what); if (!ok) ++fails; }

static studio::Stereo tone(int sr, double seconds, double f, double a0, double a1) {   // a tone from a0 to a1 s
    studio::Stereo s((size_t)(seconds * sr));
    for (size_t i = (size_t)(a0 * sr); i < std::min(s.size(), (size_t)(a1 * sr)); ++i) s.L[i] = s.R[i] = (float)(0.3 * std::sin(2 * M_PI * f * i / sr));
    return s;
}

int main() {
    const int sr = 44100;
    studio::Log::get().setLevel(studio::Log::Warn);
    std::printf("ARA session map\n");

    check(ara::displayName("3-Lead Vox") == "Lead Vox" && ara::displayName("Bass") == "Bass" && ara::displayName("12-") == "12-", "names: Live's '<n>-' prefix is dropped");
    check(!ara::isLane("1-Vox", 65536) && ara::isLane("1-Vox - Lane", 65537) && ara::isLane("x", 3), "lanes: by order and by name");

    // two sources and a layout
    const studio::Stereo srcA = tone(sr, 10, 220, 0, 10), srcB = tone(sr, 4, 440, 0, 4);
    auto lookup = [&](const std::string& id) -> const studio::Stereo* { return id == "A" ? &srcA : id == "B" ? &srcB : nullptr; };
    ara::TrackInfo vox{ "1-Vox#65536", "Vox", 65536, false, { { "A", "441000@44100", 2.0, 3.0, 5.0, 3.0 } } };
    ara::TrackInfo gtr{ "2-Gtr#131072", "Gtr", 131072, false, { { "B", "176400@44100", 0.0, 4.0, 1.0, 4.0 }, { "Z", "1@1", 0, 1, 20, 1 } } };
    ara::TrackInfo lane{ "1-Vox - Lane#65537", "Vox - Lane", 65537, true, { { "A", "441000@44100", 0, 1, 0, 1 } } };
    ara::Layout L; L.tracks = { gtr, vox, lane };
    auto st = L.sessionTracks();
    check(st.size() == 2 && st[0]->name == "Vox" && st[1]->name == "Gtr", "session tracks: host order, lanes left out");
    check(L.length(sr) == (size_t)(30 * sr), "length: rounded up to 30 s");

    int missing = 0, stretched = 0;
    auto y = ara::assemble(vox, lookup, sr, L.length(sr), &missing, &stretched);
    const size_t p = (size_t)(5.5 * sr), q = (size_t)(2.5 * sr);
    check(y.size() == L.length(sr) && y.L[p] == srcA.L[q] && y.L[(size_t)(4.9 * sr)] == 0 && y.L[(size_t)(8.1 * sr)] == 0 && missing == 0 && stretched == 0, "assemble: the region lands at its timeline position, sample exact");
    missing = 0; ara::assemble(gtr, lookup, sr, L.length(sr), &missing);
    check(missing == 1, "assemble: a source that is not loaded yet counts as missing");
    ara::TrackInfo slow = vox; slow.regions[0].playDur = 6.0; stretched = 0;
    auto z = ara::assemble(slow, lookup, sr, L.length(sr), nullptr, &stretched);
    check(stretched == 1 && std::abs(z.L[(size_t)(8.0 * sr)]) > 0 && z.L[(size_t)(11.1 * sr)] == 0, "assemble: a stretched region is varispeeded to fit its timeline length");

    // changed ranges
    ara::TrackInfo moved = vox; moved.regions[0].playStart = 7.0;
    auto r = ara::changedRange(vox, moved, sr);
    check(r.a == (size_t)(5.0 * sr) && r.b == (size_t)(10.0 * sr), "changed range: old and new place of a moved region");
    check(ara::changedRange(vox, vox, sr).len() == 0, "changed range: nothing changed, nothing to re-learn");

    // cache keys
    const auto k = ara::cacheKey(vox, sr);
    check(k.size() == 16 && k == ara::cacheKey(vox, sr), "cache key: stable");
    ara::TrackInfo renamed = vox; renamed.name = "Lead";
    check(k == ara::cacheKey(renamed, sr), "cache key: a rename keeps the learned frames");
    check(k != ara::cacheKey(moved, sr) && k != ara::cacheKey(vox, 48000), "cache key: layout and rate change it");
    check(k == ara::cacheKey(vox, sr), "cache key: the session length does not (frames are fitted)");
    ara::TrackInfo rerec = vox; rerec.regions[0].sourceSig = "441001@44100";
    check(k != ara::cacheKey(rerec, sr), "cache key: a re-recorded source at the same path changes it");

    // Studio entry points + the frames cache
    std::vector<studio::Stereo> audio = { y, ara::assemble(gtr, lookup, sr, L.length(sr)) };
    std::vector<studio::TrackState> ts(2); ts[0].name = "Vox"; ts[1].name = "Gtr";
    studio::Studio S; S.setSession(audio, ts, sr); S.learnMissing();
    const auto fresh = S.learned[0];
    const std::string path = (std::filesystem::temp_directory_path() / ("am_ara_test_" + k + ".amlf")).string();
    check(ara::saveFrames(path, fresh), "frames: saved");
    studio::TrackLearn back; const bool loaded = ara::loadFrames(path, back);
    check(loaded && back.levelDb == fresh.levelDb && back.flux == fresh.flux && back.f0 == fresh.f0 && back.sr == sr, "frames: load gives the same frames");
    studio::Studio S2; S2.setSession(audio, ts, sr); S2.learned[0] = back; S2.learnMissing();
    check(S2.learned[0].phrases.size() == fresh.phrases.size() && S2.learned[0].onsets == fresh.onsets && S2.learned[1].levelDb == S.learned[1].levelDb, "learnMissing: cached frames derive to the same result, missing ones are learned");
    // a longer session: the fitted frames give the same result as learning the longer track
    {
        const size_t len2 = L.length(sr) * 2;
        studio::TrackLearn f = back; const bool fit = ara::fitFrames(f, len2);
        studio::Stereo y2 = y; y2.resize(len2);
        studio::Studio S4; S4.setSession({ y2, ara::assemble(gtr, lookup, sr, len2) }, ts, sr); S4.learned[0] = f; S4.learnMissing();
        const auto direct = studio::learnTrack(y2, sr, S4.learnSettings);
        check(fit && f.levelDb.size() == direct.levelDb.size() && f.levelDb.back() == direct.levelDb.back() && f.hfDb.back() == direct.hfDb.back()
              && S4.learned[0].onsets == direct.onsets, "fitFrames: a longer session needs no re-learn");
    }
    std::remove(path.c_str());
    check(!ara::loadFrames(path, back), "frames: a missing file is a cache miss");

    // an edit: move the vox region, re-learn only that section
    S2.replaceTrackAudio(0, ara::assemble(moved, lookup, sr, L.length(sr)));
    S2.relearnSection(r, 0);
    studio::Studio S3; S3.setSession({ ara::assemble(moved, lookup, sr, L.length(sr)), audio[1] }, ts, sr); S3.learnMissing();
    check(S2.learned[0].phrases.size() == S3.learned[0].phrases.size() && S2.learned[0].phrases.size() >= 1
          && std::abs((double)S2.learned[0].phrases[0].a - S3.learned[0].phrases[0].a) < 0.02 * sr, "edit: a section re-learn matches learning the moved track from scratch");

    // resampler: accuracy, anti-aliasing, speed
    {
        auto err = [](double in, double out, double f) {
            const size_t n = (size_t)(2 * in); std::vector<float> x(n);
            for (size_t i = 0; i < n; ++i) x[i] = (float)(0.5 * std::sin(2 * M_PI * f * i / in));
            const auto y = ara::Resampler(in, out).process(x.data(), n);
            double e = 0, r = 0;
            for (size_t j = 200; j + 200 < y.size(); ++j) { const double ref = 0.5 * std::sin(2 * M_PI * f * j / out); e = std::max(e, std::abs(y[j] - ref)); r += y[j] * (double)y[j]; }
            return std::make_pair(e, std::sqrt(r / (double)y.size()));
        };
        const auto a = err(48000, 44100, 1000), b = err(44100, 48000, 5000), c = err(48000, 44100, 15000), d = err(48000, 44143.7, 1000);
        const auto alias = err(48000, 44100, 23500);
        std::printf("    resample err: 48k->44.1k 1k %.1e, 44.1k->48k 5k %.1e, 15k %.1e, odd ratio %.1e; 23.5k alias rms %.1e\n", a.first, b.first, c.first, d.first, alias.second);
        check(a.first < 1e-3 && b.first < 1e-3 && c.first < 1e-3 && d.first < 2e-3, "resample: a sine comes out as the same sine (error < -60 dB)");
        check(alias.second < 3.5e-3, "resample: content above the new Nyquist is removed (< -46 dB)");
        std::vector<float> x((size_t)(48000 * 120)); for (size_t i = 0; i < x.size(); ++i) x[i] = (float)std::sin(i * 0.01);
        const auto t0 = std::chrono::steady_clock::now();
        const auto y = ara::Resampler(48000, 44100).process(x.data(), x.size());
        const double s = std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
        std::printf("    resample speed: 120 s mono 48k->44.1k in %.2f s (%.0fx realtime per channel)\n", s, 120 / s);
        check(y.size() == (size_t)(44100 * 120) && 120 / s > 150, "resample: faster than 150x realtime per channel");
    }

    // phase 3: placement matching, host tempo map, key signature
    {
        const ara::RegionInfo r{ "A", "441000@44100", 2.0, 3.0, 5.0, 3.0 };
        check(ara::samePlacement(r, "A", 2.0, 3.0, 5.0, 3.0) && ara::samePlacement(r, "A", 2.0 + 5e-8, 3.0, 5.0 - 5e-8, 3.0 + 5e-8), "placement: same region, within 1e-7");
        check(!ara::samePlacement(r, "A", 2.0, 3.0, 5.0 + 2e-7, 3.0), "placement: a moved playStart differs");
        const std::vector<ara::RegionInfo> rendered = { { "B", "x", 0, 4, 1, 4 }, r };
        check(ara::renderedHere(rendered, "A", 2.0, 3.0, 5.0, 3.0) && ara::renderedHere(rendered, "B", 0, 4, 1, 4), "rendered here: found among several rendered regions");
        check(!ara::renderedHere(rendered, "A", 2.0, 3.0, 5.5, 3.0) && !ara::renderedHere(rendered, "C", 2.0, 3.0, 5.0, 3.0) && !ara::renderedHere(rendered, "A", 2.5, 3.0, 5.0, 3.0)
              && !ara::renderedHere({}, "A", 2.0, 3.0, 5.0, 3.0), "rendered here: moved playStart, different source or different srcStart is not a match");
        bool varies = true;
        check(std::abs(ara::tempoFromEntries({ { 0, 0 }, { 2, 4 }, { 4, 8 }, { 10, 20 } }, &varies) - 120) < 1e-9 && !varies, "tempo map: constant 120 BPM, no variation");
        check(std::abs(ara::tempoFromEntries({ { 0, 0 }, { 2, 4 }, { 4, 8 } }, nullptr) - 120) < 1e-9, "tempo map: works without the varies flag");
        varies = false;   // 120 BPM for 2 s (4 quarters), then 60 BPM (2 quarters in 2 s)
        check(std::abs(ara::tempoFromEntries({ { 0, 0 }, { 2, 4 }, { 4, 6 } }, &varies) - 120) < 1e-9 && varies, "tempo map: a change reports the first segment's BPM and varies");
        varies = true;
        check(ara::tempoFromEntries({}, &varies) == 0 && !varies && ara::tempoFromEntries({ { 0, 0 } }, &varies) == 0 && !varies, "tempo map: empty or one entry gives 0");
        check(ara::pitchClassFromFifths(0) == 0 && ara::pitchClassFromFifths(1) == 7 && ara::pitchClassFromFifths(-1) == 5 && ara::pitchClassFromFifths(2) == 2 && ara::pitchClassFromFifths(-3) == 3, "key: fifths -> pitch class (C, G, F, D, Eb)");
        const unsigned char minor[12] = { 1, 0, 1, 1, 0, 1, 0, 1, 1, 0, 1, 0 }, major[12] = { 1, 0, 1, 0, 1, 1, 0, 1, 0, 1, 0, 1 };
        check(ara::minorFromIntervals(minor) && !ara::minorFromIntervals(major) && !ara::minorFromIntervals(nullptr), "key: minor third without a major third means minor");
    }

    std::printf(fails ? "%d FAILED\n" : "all passed\n", fails);
    return fails ? 1 : 0;
}
