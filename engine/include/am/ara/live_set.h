#pragma once
// Milestone 4.2: the Live set as the AutoMalign Remote Script reports it (UDP 47866, JSON "am": 2), parsed by the plugin.
// Nodes: tracks "t<i>", returns "r<i>", "main". parent = where the output goes ("" = external / sends only).
// es = effective solo (soloed itself or under a soloed group). Each Auto Malign instance (Link ID) with its L_up:
// the latency upstream of it (P2: Live's song position is not corrected for it).
// Header-only, no allocation in the audio-thread helpers (soloDry, sequenceTrack).
#include <string>
#include <string_view>
#include <vector>
#include <cctype>
#include <cstdint>

namespace am::ara {

struct LiveInst { int id = 0, lup = 0; std::string name; };
struct LiveNode {
    std::string id, name, kind, out, parent;   // kind: audio / midi / group / return / main
    int idx = 0, solo = 0, es = 0, chain = 0, in = 0, nc = 0;   // nc: Live doesn't compensate it (return routed to a track / with its own sends on)
    std::vector<std::string> kids;
    std::vector<LiveInst> inst;
};

// "<track#>-<name>" -> "<name>"; take lanes "<track> - Lane ..." -> "<track>" (no allocation).
inline std::string_view sequenceTrackName(std::string_view raw) {
    size_t k = 0; while (k < raw.size() && std::isdigit((unsigned char)raw[k])) ++k;
    if (k > 0 && k + 1 < raw.size() && raw[k] == '-') raw.remove_prefix(k + 1);
    if (auto p = raw.find(" - Lane"); p != std::string_view::npos) raw = raw.substr(0, p);
    return raw;
}

struct LiveSet {
    int anySolo = 0;
    std::string version, returns;
    std::vector<LiveNode> nodes;

    const LiveNode* byId(std::string_view id) const { for (auto& n : nodes) if (n.id == id) return &n; return nullptr; }
    const LiveNode* track(int index) const {   // song.tracks[index]
        if (index < 0) return nullptr;
        for (auto& n : nodes) if (n.id.size() > 1 && n.id[0] == 't' && n.idx == index) return &n;
        return nullptr;
    }
    const LiveInst* inst(int linkId, const LiveNode** where = nullptr) const {
        for (auto& n : nodes) for (auto& i : n.inst) if (i.id == linkId) { if (where) *where = &n; return &i; }
        return nullptr;
    }

    // The Live track an ARA region sequence belongs to. Live 13: order = track index * 65536 (lanes +1), name
    // "<track#>-<name>". The index is trusted only when the name agrees (0- or 1-based); else a unique name match.
    const LiveNode* sequenceTrack(std::string_view rawName, int order) const {
        const auto nm = sequenceTrackName(rawName);
        const int ix = order / 65536;
        for (int base : { 0, -1 })
            if (auto* t = track(ix + base); t != nullptr && t->name == nm) return t;
        const LiveNode* hit = nullptr; int hits = 0;
        for (auto& n : nodes) if (n.id.size() > 1 && n.id[0] == 't' && n.name == nm) { hit = &n; ++hits; }
        return hits == 1 ? hit : nullptr;
    }

    // Process on solo OFF: a soloed track's ARA regions play dry. Unknown track (no mapping): dry whenever anySolo
    // (a track that isn't soloed is muted by Live anyway).
    bool soloDry(std::string_view rawSeqName, int order, bool processOnSolo) const {
        if (processOnSolo || !anySolo) return false;
        const auto* t = sequenceTrack(rawSeqName, order);
        return t == nullptr || t->es != 0;
    }
    bool mainFxOff(bool processOnSolo) const { return anySolo && !processOnSolo; }

    // L_up of a node's first Auto Malign instance, or -1.
    static int lupOf(const LiveNode& n) { return n.inst.empty() ? -1 : n.inst.front().lup; }

    // The routing tree, Main at the top (debug view, live-graph.txt).
    std::string tree() const {
        std::string s;
        auto row = [&](auto& self, const LiveNode& n, int depth, int guard) -> void {
            s.append((size_t)depth * 2, ' ');
            s += n.name + " [" + n.kind + "]";
            if (n.kind != "main") s += std::string(" solo=") + (n.solo ? "1" : "0") + " eff=" + (n.es ? "1" : "0");
            s += " in=" + std::to_string(n.in) + " chain=" + std::to_string(n.chain);
            if (n.nc) s += " NOT COMPENSATED by Live";
            for (auto& i : n.inst) s += "  AM#" + std::to_string(i.id) + " L_up=" + std::to_string(i.lup);
            s += "\n";
            if (n.kind == "return") { s.append((size_t)depth * 2 + 2, ' '); s += "(fed by the sends of " + std::to_string(n.kids.size()) + " tracks)\n"; return; }
            if (guard > 32) return;
            for (auto& k : n.kids) if (auto* c = byId(k)) self(self, *c, depth + 1, guard + 1);
        };
        if (auto* m = byId("main")) row(row, *m, 0, 0);
        for (auto& n : nodes) if (n.parent.empty() && n.kind != "main" && n.kind != "return") s += "(not on Main) " + n.name + " [" + n.kind + "] out=" + n.out + "\n";
        return s;
    }
};

} // namespace am::ara
