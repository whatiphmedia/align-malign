// SessionGraph (phase 4.1): the 3-level processing graph shared by Studio, the ARA controller and the plain instances.
//   L1 = user groups of ARA clips (doubles -> lead, then the group's level stage), L2 = each track / bus / return output,
//   L3 = Main. Per node: L/R repair -> alignment vs its reference -> level stage over its children.
// Order is bottom-up (every node after everything it depends on), each node once. A reference may never be downstream of,
// or depend on, the node it corrects: setRef() refuses it (the UI greys those out with canReference()).
// Silence rule: analysis and correction skip blocks below the gate (audio passes untouched there); creative effects are exempt.
#pragma once
#include "project.h"
#include "twotrack.h"
#include <algorithm>
#include <cmath>
#include <functional>
#include <string>
#include <vector>

namespace am::studio {

enum class NodeLevel { L1 = 1, L2 = 2, L3 = 3 };

struct NodeSettings {
    bool correct = true;      // "Correct this node" (alignment vs its reference)
    bool repair = false;      // L/R pre-process (twotrack::monoRepair). Default ON for L2 sources, OFF for L3
    int levelMode = 1;        // over the node's children: 1 balance as recorded, 0 own level, -1 off
    bool creative = false;    // creative effect: exempt from the silence gate (tails ring out)
};

struct GraphNode {
    int id = -1; NodeLevel level = NodeLevel::L2; std::string name;
    int parent = -1;          // the node whose sum this node feeds (L1 clip -> its group; L2 -> its bus or Main)
    int input = -1;           // where the node's audio comes from when it is not a sum (L2 track <- its L1 clip)
    int ref = -1;             // user-picked reference
    int track = -1;           // Studio track index (L1 clip / L2 track), -1 for groups, buses, Main
    std::vector<int> children;
    std::vector<int> feeds;   // more nodes this one's output depends on (a return: every track that can send to it)
    NodeSettings set;
};

class SessionGraph {
public:
    int add(NodeLevel lv, const std::string& name, int parent = -1, int track = -1) {
        GraphNode n; n.id = (int)nodes_.size(); n.level = lv; n.name = name; n.parent = parent; n.track = track;
        if (lv == NodeLevel::L2 && track >= 0) n.set.repair = true;           // per-source L/R repair, default ON
        nodes_.push_back(n); if (valid(parent)) nodes_[(size_t)parent].children.push_back(n.id);
        return n.id;
    }
    bool setInput(int node, int input) { if (!valid(node) || !valid(input) || node == input || reaches(input, node)) return false; nodes_[(size_t)node].input = input; return true; }
    bool addFeed(int node, int from) { if (!valid(node) || !valid(from) || node == from || reaches(from, node)) return false; nodes_[(size_t)node].feeds.push_back(from); return true; }
    size_t size() const { return nodes_.size(); }
    const GraphNode& operator[](int i) const { return nodes_[(size_t)i]; }
    GraphNode& at(int i) { return nodes_[(size_t)i]; }
    const std::vector<GraphNode>& nodes() const { return nodes_; }
    int mainNode() const { for (auto& n : nodes_) if (n.level == NodeLevel::L3) return n.id; return -1; }
    int nodeForTrack(NodeLevel lv, int track) const { for (auto& n : nodes_) if (n.level == lv && n.track == track) return n.id; return -1; }

    // What a node's output is computed from: its children (sum), its input, its reference, and, for an input that sits in an
    // L1 group, that group (its level stage rewrites the clip's output).
    std::vector<int> deps(int i) const {
        const auto& n = nodes_[(size_t)i]; std::vector<int> d = n.children;
        if (valid(n.input)) { d.push_back(n.input); const int g = nodes_[(size_t)n.input].parent; if (valid(g) && nodes_[(size_t)g].level == NodeLevel::L1) d.push_back(g); }
        if (valid(n.ref)) d.push_back(n.ref);
        d.insert(d.end(), n.feeds.begin(), n.feeds.end());
        return d;
    }
    // true if `from`'s output depends (directly or not) on `to`
    bool reaches(int from, int to) const {
        if (!valid(from) || !valid(to)) return false;
        std::vector<char> seen(nodes_.size(), 0); std::vector<int> st{ from };
        while (!st.empty()) { const int x = st.back(); st.pop_back(); if (x == to) return true; if (seen[(size_t)x]) continue; seen[(size_t)x] = 1; for (int d : deps(x)) st.push_back(d); }
        return false;
    }
    // A node may use `ref` unless it is itself, downstream of it (a bus it feeds), or depends on it in any other way.
    // Downstream nodes reach `node` through their children, so one reachability test covers both rules.
    bool canReference(int node, int ref) const { return valid(node) && valid(ref) && node != ref && !reaches(ref, node); }
    bool setRef(int node, int ref) {
        if (ref < 0) { if (valid(node)) nodes_[(size_t)node].ref = -1; return valid(node); }
        if (!canReference(node, ref)) return false; nodes_[(size_t)node].ref = ref; return true;
    }
    // Bottom-up order: each node after everything it depends on (depth-first post-order, ties in id order).
    std::vector<int> order() const {
        std::vector<int> out; std::vector<char> mark(nodes_.size(), 0);
        std::function<void(int)> visit = [&](int i) { if (mark[(size_t)i]) return; mark[(size_t)i] = 1; for (int d : deps(i)) visit(d); out.push_back(i); };
        for (size_t i = 0; i < nodes_.size(); ++i) visit((int)i);
        return out;
    }
    // L1 members of a group, in track order (the level stage's order)
    std::vector<int> l1Tracks(int group) const { std::vector<int> t; for (int c : nodes_[(size_t)group].children) if (nodes_[(size_t)c].track >= 0) t.push_back(nodes_[(size_t)c].track); std::sort(t.begin(), t.end()); return t; }
    int l1Group() const { for (auto& n : nodes_) if (n.level == NodeLevel::L1 && n.track < 0) return n.id; return -1; }
    std::vector<int> l1Groups() const { std::vector<int> v; for (auto& n : nodes_) if (n.level == NodeLevel::L1 && n.track < 0) v.push_back(n.id); return v; }

    // The graph a Studio session implies until the groups UI owns it (4.3): name tags give roles; the vocal sources
    // (lead, doubles, other, printed FX) form one L1 group; every track is an L2 node on Main.
    static SessionGraph fromProject(const ProjectState& s) {
        SessionGraph g; const int mainId = g.add(NodeLevel::L3, "Main"); g.at(mainId).set.repair = false;
        auto vocal = [](int r) { return r == TrackState::Lead || r == TrackState::Double || r == TrackState::Other || r == TrackState::PrintedFx; };
        int grp = -1; std::vector<int> clip(s.tracks.size(), -1);
        if (s.explicitGroups) {   // 4.3: the groups the user made, each with its own level mode
            for (auto& G : s.groups) { const int gi = g.add(NodeLevel::L1, G.name, -1); g.at(gi).set.levelMode = G.levelMode;
                for (size_t i = 0; i < s.tracks.size(); ++i) if (s.tracks[i].group == G.id) clip[i] = g.add(NodeLevel::L1, s.tracks[i].name, gi, (int)i); }
        } else
            for (size_t i = 0; i < s.tracks.size(); ++i) if (vocal(s.tracks[i].role)) { if (grp < 0) grp = g.add(NodeLevel::L1, "Vocal group"); clip[i] = g.add(NodeLevel::L1, s.tracks[i].name, grp, (int)i); }
        for (size_t i = 0; i < s.tracks.size(); ++i) { const auto& t = s.tracks[i];
            if (t.role == TrackState::Double && t.ref >= 0 && t.ref < (int)clip.size() && clip[i] >= 0 && clip[(size_t)t.ref] >= 0
                && g[clip[i]].parent == g[clip[(size_t)t.ref]].parent) g.setRef(clip[i], clip[(size_t)t.ref]); }
        for (size_t i = 0; i < s.tracks.size(); ++i) { const int n = g.add(NodeLevel::L2, s.tracks[i].name, mainId, (int)i); if (clip[i] >= 0) g.setInput(n, clip[i]); }
        if (grp >= 0) g.at(grp).set.levelMode = s.levelMode;
        return g;
    }
private:
    bool valid(int i) const { return i >= 0 && i < (int)nodes_.size(); }
    std::vector<GraphNode> nodes_;
};

// ---------------------------------------------------------------- silence gate
struct GateSettings { double gateDb = -60; double blockMs = 20, rampMs = 5; };
// 1 = the block (blockMs) is above the gate (RMS over both channels)
inline std::vector<uint8_t> activeBlocks(const Stereo& x, int sr, const GateSettings& gs = {}) {
    const size_t B = std::max<size_t>(1, (size_t)(sr * gs.blockMs / 1000)), nb = (x.size() + B - 1) / B; std::vector<uint8_t> a(nb, 0);
    const double thr = std::pow(10.0, gs.gateDb / 10);   // power
    for (size_t b = 0; b < nb; ++b) { double e = 0; const size_t k0 = b * B, k1 = std::min(x.size(), k0 + B);
        for (size_t k = k0; k < k1; ++k) e += 0.5 * ((double)x.L[k] * x.L[k] + (double)x.R[k] * x.R[k]); a[b] = (k1 > k0 && e / (k1 - k0) > thr); }
    return a;
}
inline std::vector<uint8_t> anyActive(std::vector<uint8_t> a, const std::vector<uint8_t>& b) { a.resize(std::max(a.size(), b.size()), 0); for (size_t i = 0; i < b.size(); ++i) a[i] |= b[i]; return a; }
// wet where the gate is open, dry where it is closed, with linear ramps (no clicks at block edges)
inline Stereo gateBlend(const Stereo& dry, const Stereo& wet, const std::vector<uint8_t>& act, int sr, const GateSettings& gs = {}) {
    const size_t n = dry.size(), B = std::max<size_t>(1, (size_t)(sr * gs.blockMs / 1000)); const int R = std::max(1, (int)(sr * gs.rampMs / 1000));
    std::vector<float> w(n); for (size_t k = 0; k < n; ++k) { const size_t b = k / B; w[k] = b < act.size() && act[b] ? 1.f : 0.f; }
    // box filter of length R: ramps centred on the edges, exact 0/1 elsewhere
    std::vector<float> s(n); double acc = 0; for (size_t k = 0; k < n; ++k) { acc += w[k]; if (k >= (size_t)R) acc -= w[k - R]; s[k] = (float)(acc / R); }
    Stereo y(n); for (size_t k = 0; k < n; ++k) { const size_t j = std::min(n - 1, k + R / 2); const float a = s[j]; y.L[k] = dry.L[k] + a * (wet.L[k] - dry.L[k]); y.R[k] = dry.R[k] + a * (wet.R[k] - dry.R[k]); }
    return y;
}

// ---------------------------------------------------------------- L/R repair pre-process (per node)
inline twotrack::MonoSettings repairSettings() { twotrack::MonoSettings m; m.maxIpdDeg = 30; m.foldHz = 120; return m; }
inline Stereo repairNode(const Stereo& x, int sr, bool creative = false, const GateSettings& gs = {}, twotrack::MonoResult* res = nullptr,
                         const twotrack::MonoSettings& ms = repairSettings()) {
    const Stereo y = twotrack::monoRepair(x, sr, ms, res);
    return creative ? y : gateBlend(x, y, activeBlocks(x, sr, gs), sr, gs);
}

// ---------------------------------------------------------------- level stage (any node over its children)
// 100 Hz-8 kHz mono band signal the level stage measures with (identical arithmetic to 0.1.7).
inline std::vector<float> levelBand(const Stereo& x, int sr) {
    std::vector<float> y(x.size()); double hp = 0, lp = 0, px = 0; const double a = std::exp(-2 * M_PI * 100.0 / sr), b = std::exp(-2 * M_PI * 8000.0 / sr);
    for (size_t k = 0; k < x.size(); ++k) { const double m = 0.5 * ((double)x.L[k] + x.R[k]); hp = a * (hp + m - px); px = m; lp = (1 - b) * hp + b * lp; y[k] = (float)lp; }
    return y;
}
// Gains for m children from the Gram matrices (m x m, row major) of their band signals before (MB) and after (MA) processing.
// mode 1: each child's share <x_i,S>/<S,S> and the sum's level return to the recording's; mode 0: each child its own level.
inline std::vector<double> levelGains(int mode, const std::vector<double>& MB, const std::vector<double>& MA, size_t m) {
    std::vector<double> g(m, 1.0);
    auto sharesOf = [&](const std::vector<double>& M, const std::vector<double>& w, std::vector<double>& sh) { double tot = 0; sh.assign(m, 0);
        for (size_t a = 0; a < m; ++a) { double v = 0; for (size_t b = 0; b < m; ++b) v += M[a * m + b] * w[b]; sh[a] = w[a] * v; tot += sh[a]; }
        for (auto& v : sh) v /= std::max(tot, 1e-30); return tot; };
    if (mode == 1) {
        std::vector<double> sb, sa; const double eb = sharesOf(MB, std::vector<double>(m, 1.0), sb);
        for (int it = 0; it < 40; ++it) {
            sharesOf(MA, g, sa); for (size_t j = 0; j < m; ++j) if (sb[j] > 0.005 && sa[j] > 0.005) g[j] *= std::sqrt(sb[j] / sa[j]);
            const double ea = sharesOf(MA, g, sa); const double k = std::sqrt(eb / std::max(ea, 1e-30)); for (auto& v : g) v *= k;
        }
    } else for (size_t j = 0; j < m; ++j) g[j] = std::sqrt(MB[j * m + j] / std::max(MA[j * m + j], 1e-30));
    for (auto& v : g) v = std::clamp(v, 0.25, 4.0);
    return g;
}
// Generic node level stage: Gram matrices over the blocks where the gate is open (mask empty = all samples).
inline std::vector<double> childLevelGains(int mode, const std::vector<Stereo>& before, const std::vector<Stereo>& after, int sr,
                                           const std::vector<uint8_t>& mask = {}, size_t block = 1) {
    const size_t m = before.size(); if (mode < 0 || m == 0) return std::vector<double>(m, 1.0);
    std::vector<std::vector<float>> b(m), a(m); for (size_t j = 0; j < m; ++j) { b[j] = levelBand(before[j], sr); a[j] = levelBand(after[j], sr); }
    auto dot = [&](const std::vector<float>& x, const std::vector<float>& y) { double v = 0; const size_t n = std::min(x.size(), y.size());
        for (size_t k = 0; k < n; ++k) if (mask.empty() || (k / block < mask.size() && mask[k / block])) v += (double)x[k] * y[k]; return v; };
    std::vector<double> MB(m * m), MA(m * m);
    for (size_t p = 0; p < m; ++p) for (size_t q = p; q < m; ++q) { MB[p * m + q] = MB[q * m + p] = dot(b[p], b[q]); MA[p * m + q] = MA[q * m + p] = dot(a[p], a[q]); }
    return levelGains(mode, MB, MA, m);
}

// ---------------------------------------------------------------- Main instance (L3): one instance, two jobs
struct MainOptions { bool repair = false; int levelMode = 1; bool processOnSolo = false; GateSettings gate; };
struct MainReport { double levelDb = 0; bool fxAdded = false; };
// 1. the arriving mix -> L3 L/R repair (if on)  2. + the session FX (left out while anySolo with Process on solo OFF; never gated)
// 3. level match to the unprocessed mix, last, so the A/B is fair including the FX.
inline Stereo processMain(const Stereo& mixIn, const Stereo& sessionFx, const Stereo& unprocessed, int sr, const MainOptions& o, bool anySolo, MainReport* rep = nullptr) {
    Stereo y = o.repair ? repairNode(mixIn, sr, false, o.gate) : mixIn;
    const bool fx = !(anySolo && !o.processOnSolo) && sessionFx.size(); if (fx) y.add(sessionFx);
    double g = 1;
    if (o.levelMode >= 0) {
        const size_t B = std::max<size_t>(1, (size_t)(sr * o.gate.blockMs / 1000));
        const auto mask = anyActive(activeBlocks(unprocessed, sr, o.gate), activeBlocks(y, sr, o.gate));
        g = childLevelGains(0, { unprocessed }, { y }, sr, mask, B)[0]; y.scale((float)g);
    }
    if (rep) { rep->levelDb = gainToDb(g); rep->fxAdded = fx; }
    return y;
}

// whole-graph render options / result (Studio::renderGraph)
struct GraphOptions { bool processOnSolo = false; GateSettings gate; };
struct GraphResult { Stereo mix, unprocessed; std::vector<Stereo> l2; MainReport main; std::vector<int> order; };

} // namespace am::studio
