#pragma once
// Milestone 4.3: the groups model, i.e. what the user dictates in the groups UI, kept in the ARA archive v2.
// Keyed by stable identities, because ARA sequence handles change on every reopen:
//   L1 clips: the audio source's persistent ID ("src:<id>"), the name as a fallback (a replaced file keeps its settings);
//   L2 / L3:  "live:<kind>:<name>", the Live node id ("t3", "r0") as a fallback (a renamed track keeps its settings).
// Name tags are read once, for a clip the model has never seen; after that the UI owns the role.
// buildGraph(): the SessionGraph from the imported routing (LiveSet, 4.2) + the ARA tracks + the model; loop-safe refs.
#include "live_set.h"
#include "../studio/graph.h"
#include "../studio/studio.h"
#include <string>
#include <vector>

namespace am::ara {

struct ClipCfg { std::string key, name; int role = 0; std::string ref; int group = -1; bool correct = true; };   // ref: the clip key a Double follows ("" = auto)
struct GroupCfg { int id = 0; std::string name; int levelMode = 1; bool correct = true; };
struct NodeCfg { std::string key, lid, name, kind, ref; bool correct = true, repair = true; int levelMode = 1; };   // L2 / L3 (engine: Part B)
struct Globals { bool processOnSolo = false; int defaultLevelMode = 1; int lookahead = 2048; };

inline const char* roleName(int r) {
    static const char* n[] = { "Harmony / other", "Lead", "Double", "Beat", "Return", "Printed FX" };
    return r >= 0 && r < 6 ? n[r] : "?";
}
inline bool vocalRole(int r) { using T = am::studio::TrackState; return r == T::Lead || r == T::Double || r == T::Other || r == T::PrintedFx; }

struct GroupsModel {
    std::vector<ClipCfg> clips;
    std::vector<GroupCfg> groups;
    std::vector<NodeCfg> nodes;
    Globals global;
    int nextGroup = 1;

    static std::string clipKey(const std::string& sourceId) { return "src:" + sourceId; }
    static std::string nodeKey(const std::string& kind, const std::string& name) { return kind == "main" ? std::string("live:main") : "live:" + kind + ":" + name; }

    ClipCfg* findClip(const std::string& key) { for (auto& c : clips) if (c.key == key) return &c; return nullptr; }
    const ClipCfg* findClip(const std::string& key) const { for (auto& c : clips) if (c.key == key) return &c; return nullptr; }
    GroupCfg* group(int id) { for (auto& g : groups) if (g.id == id) return &g; return nullptr; }
    const GroupCfg* group(int id) const { for (auto& g : groups) if (g.id == id) return &g; return nullptr; }
    NodeCfg* findNode(const std::string& key) { for (auto& n : nodes) if (n.key == key) return &n; return nullptr; }
    const NodeCfg* findNode(const std::string& key) const { for (auto& n : nodes) if (n.key == key) return &n; return nullptr; }

    int addGroup(const std::string& name) { GroupCfg g; g.id = nextGroup++; g.name = name; g.levelMode = global.defaultLevelMode; groups.push_back(g); return g.id; }
    bool removeGroup(int id) {
        for (size_t i = 0; i < groups.size(); ++i) if (groups[i].id == id) {
            groups.erase(groups.begin() + (long)i);
            for (auto& c : clips) if (c.group == id) { c.group = -1; c.ref.clear(); }
            return true;
        }
        return false;
    }
    // A double's lead must sit in its own group: moving a clip clears refs that would cross groups.
    void setClipGroup(const std::string& key, int id) {
        auto* c = findClip(key); if (!c) return;
        c->group = group(id) ? id : -1; c->ref.clear();
        for (auto& o : clips) if (o.ref == key && o.group != c->group) o.ref.clear();
    }

    // The clip's settings: by key, else by a unique name (the source was replaced); new = tags read once.
    // A new vocal clip joins the first group (made on demand), as before 4.3 when the vocal roles formed one group.
    ClipCfg& clip(const std::string& key, const std::string& name, bool* added = nullptr) {
        if (added) *added = false;
        if (auto* c = findClip(key)) { c->name = name; return *c; }
        ClipCfg* hit = nullptr; int hits = 0;
        for (auto& c : clips) if (c.name == name) { hit = &c; ++hits; }
        if (hits == 1) { for (auto& o : clips) if (o.ref == hit->key) o.ref = key; hit->key = key; return *hit; }
        ClipCfg c; c.key = key; c.name = name;
        const int t = am::studio::Studio::roleTag(name); c.role = t >= 0 ? t : (int)am::studio::TrackState::Other;
        if (vocalRole(c.role)) c.group = groups.empty() ? addGroup("Vocal group") : groups.front().id;
        clips.push_back(c); if (added) *added = true;
        return clips.back();
    }
    // An L2 / L3 node's settings: by key, else by the Live node id of the same kind (renamed), else new with the defaults.
    NodeCfg& node(const std::string& kind, const std::string& name, const std::string& lid, bool* added = nullptr) {
        if (added) *added = false;
        const std::string key = nodeKey(kind, name);
        if (auto* n = findNode(key)) { n->lid = lid; return *n; }
        if (!lid.empty()) for (auto& n : nodes) if (n.lid == lid && n.kind == kind) {
            for (auto& o : nodes) if (o.ref == n.key) o.ref = key;
            n.key = key; n.name = name; return n;
        }
        NodeCfg n; n.key = key; n.lid = lid; n.name = name; n.kind = kind; n.repair = kind != "main"; n.levelMode = global.defaultLevelMode;
        nodes.push_back(n); if (added) *added = true;
        return nodes.back();
    }

    // Roles, leads (-1 = auto), groups and Correct into the session state. keys[i] = the clip key of session track i.
    void applyTo(am::studio::ProjectState& s, const std::vector<std::string>& keys) const {
        s.explicitGroups = true; s.groups.clear();
        for (auto& g : groups) s.groups.push_back({ g.id, g.name, g.correct ? g.levelMode : -1 });
        for (size_t i = 0; i < s.tracks.size() && i < keys.size(); ++i) {
            auto& t = s.tracks[i]; const auto* c = findClip(keys[i]); if (!c) continue;
            const auto* g = group(c->group);
            t.role = c->role; t.group = g ? c->group : -1; t.correct = c->correct && (!g || g->correct); t.ref = -1;
            if (c->role == am::studio::TrackState::Double && !c->ref.empty())
                for (size_t j = 0; j < keys.size(); ++j) if (j != i && keys[j] == c->ref) { const auto* r = findClip(keys[j]); if (r && r->group == c->group) t.ref = (int)j; }
        }
    }

    // ------------------------------------------------------------ JSON (the archive v2 and groups.json)
    std::string toJson() const {
        using am::studio::jsonEscape; using am::studio::num;
        auto b = [](bool v) { return v ? "true" : "false"; };
        std::string o = "{\"format\":\"auto-malign-groups\",\"version\":1,\"global\":{\"processOnSolo\":" + std::string(b(global.processOnSolo))
                      + ",\"defaultLevelMode\":" + num(global.defaultLevelMode) + ",\"lookahead\":" + num(global.lookahead) + "},\"nextGroup\":" + num(nextGroup) + ",\"groups\":[";
        for (size_t i = 0; i < groups.size(); ++i) { auto& g = groups[i];
            o += (i ? "," : "") + std::string("{\"id\":") + num(g.id) + ",\"name\":\"" + jsonEscape(g.name) + "\",\"levelMode\":" + num(g.levelMode) + ",\"correct\":" + b(g.correct) + "}"; }
        o += "],\"clips\":[";
        for (size_t i = 0; i < clips.size(); ++i) { auto& c = clips[i];
            o += (i ? "," : "") + std::string("{\"key\":\"") + jsonEscape(c.key) + "\",\"name\":\"" + jsonEscape(c.name) + "\",\"role\":" + num(c.role) + ",\"roleName\":\"" + roleName(c.role)
               + "\",\"ref\":\"" + jsonEscape(c.ref) + "\",\"group\":" + num(c.group) + ",\"correct\":" + b(c.correct) + "}"; }
        o += "],\"nodes\":[";
        for (size_t i = 0; i < nodes.size(); ++i) { auto& n = nodes[i];
            o += (i ? "," : "") + std::string("{\"key\":\"") + jsonEscape(n.key) + "\",\"lid\":\"" + jsonEscape(n.lid) + "\",\"name\":\"" + jsonEscape(n.name) + "\",\"kind\":\"" + jsonEscape(n.kind)
               + "\",\"ref\":\"" + jsonEscape(n.ref) + "\",\"correct\":" + b(n.correct) + ",\"repair\":" + b(n.repair) + ",\"levelMode\":" + num(n.levelMode) + "}"; }
        return o + "]}";
    }
    static bool fromJson(const std::string& text, GroupsModel& out) {
        am::studio::Json j; if (!am::studio::parseJson(text, j) || j.t != am::studio::Json::Obj || j.str("format") != "auto-malign-groups") return false;
        GroupsModel m;
        if (auto* g = j.get("global")) { m.global.processOnSolo = g->num("processOnSolo", 0) > 0.5; m.global.defaultLevelMode = (int)g->num("defaultLevelMode", 1); m.global.lookahead = (int)g->num("lookahead", 2048); }
        m.nextGroup = (int)j.num("nextGroup", 1);
        if (auto* a = j.get("groups")) for (auto& e : a->a) { GroupCfg g; g.id = (int)e.num("id", 0); g.name = e.str("name"); g.levelMode = (int)e.num("levelMode", 1); g.correct = e.num("correct", 1) > 0.5; m.groups.push_back(g); m.nextGroup = std::max(m.nextGroup, g.id + 1); }
        if (auto* a = j.get("clips")) for (auto& e : a->a) { ClipCfg c; c.key = e.str("key"); c.name = e.str("name"); c.role = (int)e.num("role", 0); c.ref = e.str("ref"); c.group = (int)e.num("group", -1); c.correct = e.num("correct", 1) > 0.5; m.clips.push_back(c); }
        if (auto* a = j.get("nodes")) for (auto& e : a->a) { NodeCfg n; n.key = e.str("key"); n.lid = e.str("lid"); n.name = e.str("name"); n.kind = e.str("kind"); n.ref = e.str("ref");
            n.correct = e.num("correct", 1) > 0.5; n.repair = e.num("repair", 1) > 0.5; n.levelMode = (int)e.num("levelMode", 1); m.nodes.push_back(n); }
        out = std::move(m); return true;
    }
};

// ---------------------------------------------------------------- test hook (4.4): UI edits by name, for unattended Live tests
// ops = [{"op": "role", "clip": "Dbl L", "role": "Double"}, ...]. Ops: role, lead (clip, lead: name or "" = auto),
// clip.group (clip, group: name or "" = none), group.new (name), group.rename (from, to), group.delete (name),
// group.level (group, level: balance|own|off), node.ref (node, ref: name or ""), node.repair (node, on), solo_process (on).
// Returns the number of failed ops; `log` gets one line per op. `clips` = an L1 setting changed (re-render).
inline int applyTestOps(GroupsModel& m, const am::studio::Json& ops, std::string& log, bool& clips) {
    using am::studio::Json; int fails = 0; clips = false;
    auto clipBy = [&](const std::string& n) -> ClipCfg* { for (auto& c : m.clips) if (c.name == n) return &c; return nullptr; };
    auto groupBy = [&](const std::string& n) -> GroupCfg* { for (auto& g : m.groups) if (g.name == n) return &g; return nullptr; };
    auto nodeBy = [&](const std::string& n) -> NodeCfg* { for (auto& x : m.nodes) if (x.name == n || x.name.substr(x.name.find('-') + 1) == n) return &x; return nullptr; };
    auto level = [](const std::string& s) { return s == "own" ? 0 : s == "off" ? -1 : 1; };
    for (auto& o : ops.a) {
        const std::string op = o.str("op"); std::string err;
        if (op == "role") {
            int r = -1; for (int i = 0; i < 6; ++i) if (o.str("role") == roleName(i) || (i == 0 && o.str("role") == "Harmony")) r = i;
            auto* c = clipBy(o.str("clip"));
            if (!c) err = "no clip"; else if (r < 0) err = "no role"; else { c->role = r; if (r != (int)am::studio::TrackState::Double) c->ref.clear(); clips = true; }
        } else if (op == "lead") {
            auto* c = clipBy(o.str("clip")); auto* l = o.str("lead").empty() ? nullptr : clipBy(o.str("lead"));
            if (!c) err = "no clip"; else if (!o.str("lead").empty() && !l) err = "no lead clip"; else if (l && l->group != c->group) err = "lead not in the same group";
            else { c->ref = l ? l->key : ""; clips = true; }
        } else if (op == "clip.group") {
            auto* c = clipBy(o.str("clip")); auto* g = o.str("group").empty() ? nullptr : groupBy(o.str("group"));
            if (!c) err = "no clip"; else if (!o.str("group").empty() && !g) err = "no group"; else { m.setClipGroup(c->key, g ? g->id : -1); clips = true; }
        } else if (op == "group.new") { if (groupBy(o.str("name"))) err = "exists"; else { m.addGroup(o.str("name")); clips = true; }
        } else if (op == "group.rename") { auto* g = groupBy(o.str("from")); if (!g) err = "no group"; else { g->name = o.str("to"); clips = true; }
        } else if (op == "group.delete") { auto* g = groupBy(o.str("name")); if (!g) err = "no group"; else { m.removeGroup(g->id); clips = true; }
        } else if (op == "group.level") { auto* g = groupBy(o.str("group")); if (!g) err = "no group"; else { g->levelMode = level(o.str("level")); clips = true; }
        } else if (op == "node.ref") {
            auto* n = nodeBy(o.str("node")); auto* r = o.str("ref").empty() ? nullptr : nodeBy(o.str("ref"));
            if (!n) err = "no node"; else if (!o.str("ref").empty() && !r) err = "no ref node"; else n->ref = r ? r->key : "";
        } else if (op == "node.repair") { auto* n = nodeBy(o.str("node")); if (!n) err = "no node"; else n->repair = o.num("on", 1) > 0.5;
        } else if (op == "solo_process") { m.global.processOnSolo = o.num("on", 0) > 0.5;
        } else err = "unknown op";
        log += op + (err.empty() ? ": ok\n" : ": FAIL " + err + "\n"); fails += !err.empty();
    }
    return fails;
}

// ---------------------------------------------------------------- the graph from the imported routing
struct AraTrack { std::string key, name, rawName; int order = 0; };   // session track i (an ARA region sequence)

struct GraphRow {
    int node = -1;          // SessionGraph id, -1 = a header row ("No group")
    int depth = 0;
    std::string key;        // model key (clip / node), "" for L1 group rows (group id in `group`)
    std::string kind;       // clip / l1group / audio / midi / group / return / main / header
    int group = -1, ara = -1, nc = 0;
    std::string note;
};

struct BuiltGraph {
    am::studio::SessionGraph g;
    std::vector<std::string> keyOf;   // per node id: the model key ("grp:<id>" for L1 groups)
    std::vector<GraphRow> l1, l2;     // UI rows: clip groups, then the Live routing (Main at the top)
    std::vector<int> clipNode;        // per ARA track: its L1 node
    std::vector<char> autoFollower;   // per node: a Double whose lead is "auto" (4.4: it may follow any Lead of its group)
    std::vector<char> lead;           // per node: an L1 clip with the Lead role
    bool linked = false;
    int nodeOf(const std::string& key) const { for (size_t i = 0; i < keyOf.size(); ++i) if (keyOf[i] == key) return (int)i; return -1; }
    // true if `b` sits under `a` in the routing (a bus and its own members): loop-free, but redundant as a reference
    bool under(int a, int b) const { for (int x = b, guard = 0; x >= 0 && guard < 64; x = g[x].parent, ++guard) if (g[x].parent == a) return true; return false; }
    // the nodes a node may use as its reference: same level, loop-safe, not its own members; L1: clips of the same group.
    // A return may use a track that sends to it (e.g. a reverb return aligned to the lead vocal).
    bool isReturn(int i) const { return i >= 0 && (size_t)i < keyOf.size() && keyOf[(size_t)i].rfind("live:return:", 0) == 0; }
    static bool flag(const std::vector<char>& v, int i) { return i >= 0 && (size_t)i < v.size() && v[(size_t)i]; }
    std::vector<int> refChoices(int node) const {
        std::vector<int> v; if (node < 0 || node >= (int)g.size()) return v; const auto& n = g[node];
        for (auto& o : g.nodes()) {
            if (o.id == node || o.level != n.level) continue;
            if (n.level == am::studio::NodeLevel::L1 && (n.track < 0 || o.track < 0 || o.parent != n.parent)) continue;
            if (n.level == am::studio::NodeLevel::L2 && o.level != am::studio::NodeLevel::L2) continue;
            // 4.4: a return can't use another return: return-to-return sends aren't in the imported routing, so a loop can't be ruled out
            if (n.level == am::studio::NodeLevel::L2 && isReturn(node) && isReturn(o.id)) continue;
            // 4.4: a Lead can't use a Double with an auto lead in its group (the auto lead may resolve back to it)
            if (n.level == am::studio::NodeLevel::L1 && flag(lead, node) && flag(autoFollower, o.id)) continue;
            if (g.canReference(node, o.id) && !under(node, o.id)) v.push_back(o.id);
        }
        return v;
    }
};

// Makes sure the model has an entry for every ARA clip and every Live node (adds = tags read once / defaults);
// returns true if anything was added (the caller persists it).
inline bool syncModel(GroupsModel& m, const std::vector<AraTrack>& ara, const LiveSet* live) {
    bool any = false, a = false;
    for (auto& t : ara) { m.clip(t.key, t.name, &a); any |= a; }
    if (live && live->byId("main")) {
        for (auto& n : live->nodes) { m.node(n.kind, n.name, n.id, &a); any |= a; }
    } else {
        m.node("main", "Main", "main", &a); any |= a;
        for (auto& t : ara) { m.node("audio", t.name, "", &a); any |= a; }
    }
    return any;
}

inline BuiltGraph buildGraph(const GroupsModel& m, const std::vector<AraTrack>& ara, const LiveSet* live) {
    using namespace am::studio;
    BuiltGraph B; auto& g = B.g;
    auto add = [&](NodeLevel lv, const std::string& name, int parent, int track, const std::string& key) { const int id = g.add(lv, name, parent, track); B.keyOf.resize(g.size()); B.keyOf[(size_t)id] = key; return id; };
    auto applyNode = [&](int id, const NodeCfg* c) { if (!c) return; auto& s = g.at(id).set; s.correct = c->correct; s.repair = c->repair; s.levelMode = c->levelMode; };

    // L1: the groups, their clips; clips without a group stay outside
    B.clipNode.assign(ara.size(), -1);
    for (auto& G : m.groups) {
        const int gi = add(NodeLevel::L1, G.name, -1, -1, "grp:" + std::to_string(G.id)); g.at(gi).set.levelMode = G.levelMode; g.at(gi).set.correct = G.correct;
        B.l1.push_back({ gi, 0, "", "l1group", G.id });
        for (size_t i = 0; i < ara.size(); ++i) if (auto* c = m.findClip(ara[i].key); c && c->group == G.id) {
            B.clipNode[i] = add(NodeLevel::L1, ara[i].name, gi, (int)i, ara[i].key); g.at(B.clipNode[i]).set.correct = c->correct;
            B.l1.push_back({ B.clipNode[i], 1, ara[i].key, "clip", G.id, (int)i });
        }
    }
    bool header = false;
    for (size_t i = 0; i < ara.size(); ++i) if (B.clipNode[i] < 0) {
        if (!header) { B.l1.push_back({ -1, 0, "", "header", -1 }); header = true; }
        const auto* c = m.findClip(ara[i].key);
        B.clipNode[i] = add(NodeLevel::L1, ara[i].name, -1, (int)i, ara[i].key); if (c) g.at(B.clipNode[i]).set.correct = c->correct;
        B.l1.push_back({ B.clipNode[i], 1, ara[i].key, "clip", -1, (int)i });
    }
    B.lead.assign(g.size(), 0); B.autoFollower.assign(g.size(), 0);
    for (size_t i = 0; i < ara.size(); ++i) if (const auto* c = m.findClip(ara[i].key); c && B.clipNode[i] >= 0) {
        B.lead[(size_t)B.clipNode[i]] = c->role == (int)am::studio::TrackState::Lead;
        B.autoFollower[(size_t)B.clipNode[i]] = c->role == (int)am::studio::TrackState::Double && c->ref.empty();
    }
    for (size_t i = 0; i < ara.size(); ++i) if (auto* c = m.findClip(ara[i].key); c && c->role == TrackState::Double && !c->ref.empty()) {
        const int r = B.nodeOf(c->ref); if (r >= 0 && g[r].parent == g[B.clipNode[i]].parent) g.setRef(B.clipNode[i], r);
    }

    // L2 / L3: the Live routing (Main at the top), or a flat list of the ARA tracks without the link
    const int mainId = add(NodeLevel::L3, "Main", -1, -1, GroupsModel::nodeKey("main", "Main")); applyNode(mainId, m.findNode("live:main"));
    B.l2.push_back({ mainId, 0, "live:main", "main" });
    B.linked = live && live->byId("main");
    if (B.linked) {
        std::vector<std::pair<const LiveNode*, int>> made;   // live node -> graph id
        auto visit = [&](auto& self, const LiveNode& n, int parent, int depth, int guard) -> void {
            if (guard > 32) return;
            const std::string key = GroupsModel::nodeKey(n.kind, n.name);
            const int id = add(NodeLevel::L2, n.name, parent, -1, key); applyNode(id, m.findNode(key)); made.push_back({ &n, id });
            GraphRow row{ id, depth, key, n.kind, -1, -1, n.nc };
            for (size_t i = 0; i < ara.size(); ++i)
                if (live->sequenceTrack(ara[i].rawName.empty() ? ara[i].name : ara[i].rawName, ara[i].order) == &n) {
                    if (g[id].input < 0) g.setInput(id, B.clipNode[i]);
                    row.ara = (int)i; row.note += (row.note.empty() ? "clip: " : ", ") + ara[i].name;
                }
            B.l2.push_back(row);
            if (n.kind == "return") return;   // fed by every track's sends: added below
            for (auto& k : n.kids) if (auto* c = live->byId(k)) self(self, *c, id, depth + 1, guard + 1);
        };
        const LiveNode* mn = live->byId("main");
        for (auto& k : mn->kids) if (auto* c = live->byId(k)) visit(visit, *c, mainId, 1, 0);
        for (auto& n : live->nodes) if (n.parent.empty() && n.kind != "main" && n.kind != "return") { visit(visit, n, -1, 1, 0); B.l2.back().note = "not on Main (out: " + n.out + ")"; }
        // a return depends on every track that can send to it (Live lines it up with all of them)
        for (auto& [ln, id] : made) if (ln->kind == "return")
            for (auto& [tn, tid] : made) if (tn->kind == "audio" || tn->kind == "midi" || tn->kind == "group") g.addFeed(id, tid);
    } else {
        for (size_t i = 0; i < ara.size(); ++i) {
            const std::string key = GroupsModel::nodeKey("audio", ara[i].name);
            const int id = add(NodeLevel::L2, ara[i].name, mainId, (int)i, key); applyNode(id, m.findNode(key)); g.setInput(id, B.clipNode[i]);
            B.l2.push_back({ id, 1, key, "audio", -1, (int)i, 0, "clip: " + ara[i].name });
        }
    }
    for (auto& n : m.nodes) if (!n.ref.empty()) { const int a = B.nodeOf(n.key), r = B.nodeOf(n.ref); if (a >= 0 && r >= 0 && g[a].level == g[r].level && !B.under(a, r)) g.setRef(a, r); }
    return B;
}

} // namespace am::ara
