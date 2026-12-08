// Phase 4.1: SessionGraph (order, loop check, the graph a session implies), silence gate, generic level stage,
// Main instance order, and the whole-graph render with the solo rule.
#include "am/studio/studio.h"
#include <cstdio>
#include <random>
using namespace am::studio;

static int fails = 0;
static void check(bool ok, const char* what) { std::printf("%s  %s\n", ok ? "ok  " : "FAIL", what); if (!ok) ++fails; }
static Stereo noise(size_t n, int seed, double amp, double pan = 0) {
    std::mt19937 r(seed); std::normal_distribution<double> g(0, amp); Stereo s(n);
    for (size_t i = 0; i < n; ++i) { const float v = (float)g(r); s.L[i] = v * (float)std::min(1.0, 1 - pan); s.R[i] = v * (float)std::min(1.0, 1 + pan); } return s;
}
static double maxDiff(const Stereo& a, const Stereo& b) { if (a.size() != b.size()) return 1e9; double d = 0; for (size_t i = 0; i < a.size(); ++i) d = std::max({ d, (double)std::abs(a.L[i] - b.L[i]), (double)std::abs(a.R[i] - b.R[i]) }); return d; }
static double bandE(const Stereo& x, int sr) { double e = 0; for (float v : levelBand(x, sr)) e += (double)v * v; return e; }

int main() {
    {   // 1. graph: order and the loop rule
        SessionGraph g; const int M = g.add(NodeLevel::L3, "Main"), bus = g.add(NodeLevel::L2, "Vox bus", M), a = g.add(NodeLevel::L2, "Lead", bus, 0), b = g.add(NodeLevel::L2, "Dbl", bus, 1), beat = g.add(NodeLevel::L2, "Beat", M, 2);
        const int grp = g.add(NodeLevel::L1, "Vocal group"), ca = g.add(NodeLevel::L1, "Lead clip", grp, 0), cb = g.add(NodeLevel::L1, "Dbl clip", grp, 1);
        g.setInput(a, ca); g.setInput(b, cb);
        check(g.setRef(cb, ca) && g.setRef(beat, bus), "graph: a double may follow its lead; the beat may follow the vocal bus");
        check(!g.setRef(ca, ca), "graph: a node can't be its own reference");
        check(!g.canReference(a, bus) && !g.canReference(a, M), "graph: a reference can't be downstream (the bus / Main a node feeds)");
        check(!g.canReference(ca, cb), "graph: a reference can't depend on the node (the double already follows the lead)");
        check(!g.canReference(bus, beat) && !g.setRef(bus, beat), "graph: no loop through references (beat follows the bus, so the bus can't follow the beat)");
        check(!g.canReference(ca, b), "graph: an L1 clip can't follow an L2 track fed by its own group");
        const auto ord = g.order(); std::vector<int> pos(g.size()); for (size_t i = 0; i < ord.size(); ++i) pos[(size_t)ord[i]] = (int)i;
        bool bottomUp = ord.size() == g.size(); for (size_t i = 0; i < g.size(); ++i) for (int d : g.deps((int)i)) bottomUp &= pos[(size_t)d] < pos[i];
        check(bottomUp && ord.back() == M, "graph: order is bottom-up, each node once, Main last");
        check(pos[(size_t)grp] < pos[(size_t)a] && pos[(size_t)grp] < pos[(size_t)b], "graph: L1 group (its level stage) runs before the L2 tracks it feeds");
        check(g[a].set.repair && !g[M].set.repair && !g[bus].set.repair, "graph: L/R repair default ON for L2 sources, OFF on Main and buses");
    }
    {   // 2. the graph a tagged session implies
        ProjectState s; s.tracks.resize(4); const int roles[] = { TrackState::Lead, TrackState::Double, TrackState::Beat, TrackState::PrintedFx };
        for (int i = 0; i < 4; ++i) { s.tracks[(size_t)i].role = roles[i]; s.tracks[(size_t)i].name = "t" + std::to_string(i); } s.tracks[1].ref = 0; s.levelMode = 0;
        const auto g = SessionGraph::fromProject(s); const int grp = g.l1Group();
        const int c1 = g.nodeForTrack(NodeLevel::L1, 1), c0 = g.nodeForTrack(NodeLevel::L1, 0), t1 = g.nodeForTrack(NodeLevel::L2, 1);
        check(grp >= 0 && g.l1Tracks(grp) == std::vector<int>{ 0, 1, 3 } && g[grp].set.levelMode == 0, "session graph: vocal sources (lead, double, printed FX) form the L1 group; beat stays out");
        check(g[c1].ref == c0 && g[t1].input == c1 && g.mainNode() >= 0 && g[t1].parent == g.mainNode(), "session graph: double -> lead at L1; each track an L2 node on Main fed by its clip");
    }
    const int sr = 22050; const size_t n = (size_t)sr * 2;
    {   // 3. silence gate: closed blocks pass untouched, open blocks get the wet signal, ramps have no jumps
        Stereo dry = noise(n, 1, 0.1); for (size_t k = n / 2; k < n; ++k) { dry.L[k] = dry.R[k] = 1e-5f; }   // -100 dB tail
        Stereo wet = dry; wet.scale(0.5f);
        const auto act = activeBlocks(dry, sr); const auto y = gateBlend(dry, wet, act, sr);
        double tailDiff = 0; for (size_t k = n / 2 + sr / 50; k < n; ++k) tailDiff = std::max(tailDiff, (double)std::abs(y.L[k] - dry.L[k]));
        double headDiff = 0; for (size_t k = sr / 50; k < n / 2 - sr / 50; ++k) headDiff = std::max(headDiff, (double)std::abs(y.L[k] - wet.L[k]));
        check(tailDiff == 0 && headDiff == 0, "silence gate: silent blocks untouched, active blocks processed");
        Stereo ones(n), zeros(n); for (size_t k = 0; k < n; ++k) ones.L[k] = ones.R[k] = 1; std::vector<uint8_t> half(act.size(), 0); for (size_t b = 0; b < half.size() / 2; ++b) half[b] = 1;
        const auto r = gateBlend(zeros, ones, half, sr); double jump = 0; for (size_t k = 1; k < n; ++k) jump = std::max(jump, (double)std::abs(r.L[k] - r.L[k - 1]));
        check(jump <= 1.0 / (int)(sr * 0.005) + 1e-6 && jump > 0, "silence gate: switching ramps over 5 ms (no click)");
        const Stereo st = noise(n, 2, 0.1, 0.5); check(maxDiff(repairNode(st, sr), twotrack::monoRepair(st, sr, repairSettings())) == 0, "repair node: an always-active source gets exactly monoRepair (30 deg, fold 120 Hz)");
    }
    {   // 4. generic level stage over any node's children
        const auto x0 = noise(n, 3, 0.2), x1 = noise(n, 4, 0.1, 0.4); auto y0 = x0, y1 = x1; y0.scale(1.6f); y1.scale(0.7f);
        const auto g1 = childLevelGains(1, { x0, x1 }, { y0, y1 }, sr); Stereo sb(n), sa(n); sb.add(x0); sb.add(x1); sa.add(y0, (float)g1[0]); sa.add(y1, (float)g1[1]);
        check(std::abs(10 * std::log10(bandE(sa, sr) / bandE(sb, sr))) < 0.05 && std::abs(g1[0] * 1.6 - 1) < 0.02 && std::abs(g1[1] * 0.7 - 1) < 0.02, "level stage (balance): shares and the sum's level restored");
        const auto g0 = childLevelGains(0, { x0, x1 }, { y0, y1 }, sr); check(std::abs(g0[0] * 1.6 - 1) < 1e-3 && std::abs(g0[1] * 0.7 - 1) < 1e-3, "level stage (own level): each child back to its own level");
        check(childLevelGains(-1, { x0 }, { y0 }, sr)[0] == 1.0, "level stage off: unity");
        Stereo q = x0; for (size_t k = n / 2; k < n; ++k) { q.L[k] = q.R[k] = 0; } Stereo qy = q; for (size_t k = n / 2; k < n; ++k) { qy.L[k] = qy.R[k] = 0.3f; }   // processed adds noise in silence
        const size_t B = (size_t)(sr * 0.02); const auto gm = childLevelGains(0, { q }, { qy }, sr, activeBlocks(q, sr), B)[0];
        check(std::abs(gm - 1) < 1e-6, "level stage: blocks below the gate are left out of the measurement");
    }
    {   // 5. Main: repair -> session FX -> level match, last
        const auto mix = noise(n, 5, 0.2), fx = noise(n, 6, 0.1), unproc = noise(n, 7, 0.15); MainOptions o; MainReport r;
        const auto y = processMain(mix, fx, unproc, sr, o, false, &r);
        check(r.fxAdded && std::abs(10 * std::log10(bandE(y, sr) / bandE(unproc, sr))) < 0.01, "Main: session FX added, then the level matched to the unprocessed mix (within 0.01 dB)");
        Stereo withFx = mix; withFx.add(fx); withFx.scale((float)dbToGain(r.levelDb)); check(maxDiff(withFx, y) < 1e-6, "Main: the level match is last (one gain over mix + FX)");
        MainReport rs; processMain(mix, fx, unproc, sr, o, true, &rs); check(!rs.fxAdded, "Main: a solo with Process on solo OFF leaves the session FX out");
        o.processOnSolo = true; processMain(mix, fx, unproc, sr, o, true, &rs); check(rs.fxAdded, "Main: Process on solo ON keeps the session FX");
        MainOptions off; off.levelMode = -1; check(maxDiff(processMain(mix, Stereo(), unproc, sr, off, false), mix) == 0, "Main: repair off + level off + no FX = untouched");
    }
    {   // 6. whole-graph render: solo rule end to end
        std::vector<Stereo> au{ noise(n, 8, 0.2), noise(n, 9, 0.2, -0.6), noise(n, 10, 0.1) }; std::vector<TrackState> ts(3); ts[0].name = "lead [lead]"; ts[1].name = "dbl [double]"; ts[2].name = "beat [beat]";
        Studio st; st.setSession(au, ts, sr); st.learnMissing(); st.state.doublesOn = 1; st.state.throwsOn = 1; st.state.tracks[0].sendRevDb = -6;
        const auto g = SessionGraph::fromProject(st.state); auto s = st.state; s.tracks[1].solo = true;
        const auto off = st.renderGraph(s, g); GraphOptions on; on.processOnSolo = true; const auto onR = st.renderGraph(s, g, on);
        Stereo d1 = au[1]; { const auto& t = s.tracks[1]; const double gg = dbToGain(t.gainDb); for (size_t k = 0; k < n; ++k) { d1.L[k] *= (float)(gg * std::min(1.0, 1 - t.pan)); d1.R[k] *= (float)(gg * std::min(1.0, 1 + t.pan)); } }
        check(maxDiff(off.l2[1], d1) == 0 && off.l2[0].size() == 0 && !off.main.fxAdded, "graph render, solo OFF: the soloed double plays dry, others silent, session FX out");
        check(maxDiff(onR.l2[1], d1) > 1e-4 && onR.main.fxAdded, "graph render, solo ON: the soloed double stays processed, FX kept");
        const auto full = st.renderGraph(st.state, g);
        check(full.order.size() == g.size() && std::abs(full.main.levelDb) < 12 && std::abs(10 * std::log10(bandE(full.mix, sr) / bandE(full.unprocessed, sr))) < 0.01, "graph render: Main level-matched to the unprocessed mix");
    }
    std::printf(fails ? "%d FAILED\n" : "all checks passed\n", fails);
    return fails ? 1 : 0;
}
